// SPDX-License-Identifier: GPL-3.0-only
#include "CudaD3D12Bridge.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#include "OpticalFlow.h"

namespace resolve_dlss5 {
namespace {
using Microsoft::WRL::ComPtr;

bool isDevicePointer(CUdeviceptr ptr) noexcept {
    if (!ptr) return false;
    unsigned int memType = 0;
    const CUresult r = cuPointerGetAttribute(&memType, CU_POINTER_ATTRIBUTE_MEMORY_TYPE, ptr);
    return r == CUDA_SUCCESS && memType == CU_MEMORYTYPE_DEVICE;
}

struct SharedBuffer {
    ComPtr<ID3D12Resource> d3d;
    HANDLE handle = nullptr;
    CUexternalMemory cuMem = nullptr;
    CUdeviceptr cuPtr = 0;
    UINT64 bytes = 0;

    bool create(ID3D12Device* device, UINT64 sizeBytes, D3D12_RESOURCE_STATES initialState) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = 1;
        heap.VisibleNodeMask = 1;

        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = sizeBytes;
        desc.Height = 1;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
                                                   initialState, nullptr, IID_PPV_ARGS(&d3d)))) {
            return false;
        }
        if (FAILED(device->CreateSharedHandle(d3d.Get(), nullptr, GENERIC_ALL, nullptr, &handle))) {
            return false;
        }
        const D3D12_RESOURCE_ALLOCATION_INFO allocInfo =
            device->GetResourceAllocationInfo(0, 1, &desc);
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC memDesc{};
        memDesc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;
        memDesc.handle.win32.handle = handle;
        memDesc.size = allocInfo.SizeInBytes;
        memDesc.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
        if (cuImportExternalMemory(&cuMem, &memDesc) != CUDA_SUCCESS) {
            return false;
        }
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC bufDesc{};
        bufDesc.offset = 0;
        bufDesc.size = sizeBytes;
        if (cuExternalMemoryGetMappedBuffer(&cuPtr, cuMem, &bufDesc) != CUDA_SUCCESS) {
            return false;
        }
        bytes = sizeBytes;
        return true;
    }

    void release(bool sameCtx) noexcept {
        if (sameCtx && cuMem) {
            cuDestroyExternalMemory(cuMem);
        }
        cuMem = nullptr;
        cuPtr = 0;
        if (handle) {
            CloseHandle(handle);
            handle = nullptr;
        }
        d3d.Reset();
        bytes = 0;
    }
};
}  // namespace

struct CudaD3D12Bridge::Impl {
    std::string lastError;
    ID3D12Device* boundDevice = nullptr;
    CUcontext boundContext = nullptr;
    int width = 0;
    int height = 0;
    bool active = false;

    SharedBuffer input;
    SharedBuffer output;
    SharedBuffer refInput;  // Lazy: allocated only on seek/first-frame NVOF

    // Lazy NVOF shared buffers (sized for targetWidth x targetHeight, worst-case grid=2)
    int nvofTW = 0;
    int nvofTH = 0;
    std::array<SharedBuffer, 2> proxyRgba8;  // Ping-pong curr/prev packed ABGR8
    SharedBuffer fwdSparse;                  // int16x2
    SharedBuffer bwdSparse;                  // int16x2
    SharedBuffer fwdCost;                    // packed uint8
    SharedBuffer bwdCost;                    // packed uint8

    // Ping-pong proxy cache metadata for zero-fetch sequential NVOF / Laminar
    int currProxyIdx = 0;
    bool prevProxyValid = false;
    double lastProxyTime = 0.0;
    int lastProxyW = 0, lastProxyH = 0, lastProxyTW = 0, lastProxyTH = 0;
    InputEncoding lastProxyEncoding = InputEncoding::Automatic;
    float lastProxyPaperWhite = 1.0f, lastProxyRefWhite = 203.0f, lastProxyPeak = 1000.0f;
    bool lastProxyPremult = false;
    FlowMethod lastProxyFlowMethod = FlowMethod::None;
    int lastProxyFlowQuality = -1;

    ComPtr<ID3D12Fence> d3dFence;
    HANDLE fenceHandle = nullptr;
    CUexternalSemaphore cuSem = nullptr;
    std::uint64_t fenceValue = 0;

    ~Impl() { release(); }

    bool fail(const std::string& msg) {
        lastError = msg;
        writeDiagnosticLog("CudaD3D12Bridge: " + msg);
        return false;
    }

    void invalidatePrevProxy() noexcept { prevProxyValid = false; }

    void releaseNvofBuffers(bool sameCtx) noexcept {
        proxyRgba8[0].release(sameCtx);
        proxyRgba8[1].release(sameCtx);
        fwdSparse.release(sameCtx);
        bwdSparse.release(sameCtx);
        fwdCost.release(sameCtx);
        bwdCost.release(sameCtx);
        nvofTW = 0;
        nvofTH = 0;
        currProxyIdx = 0;
        invalidatePrevProxy();
    }

    void release() noexcept {
        // Resolve destroys OFX instances on non-CUDA UI threads or after CUDA
        // context teardown. Only call cuDestroyExternal* when the owning CUDA
        // context is currently bound on this thread.
        CUcontext currentCtx = nullptr;
        const bool sameCtx = (boundContext != nullptr) &&
                             (cuCtxGetCurrent(&currentCtx) == CUDA_SUCCESS) &&
                             (currentCtx == boundContext);
        if (sameCtx && cuSem) {
            cuDestroyExternalSemaphore(cuSem);
        }
        cuSem = nullptr;
        if (fenceHandle) {
            CloseHandle(fenceHandle);
            fenceHandle = nullptr;
        }
        d3dFence.Reset();

        releaseNvofBuffers(sameCtx);
        refInput.release(sameCtx);
        output.release(sameCtx);
        input.release(sameCtx);

        boundDevice = nullptr;
        boundContext = nullptr;
        width = 0;
        height = 0;
        fenceValue = 0;
        active = false;
    }

    bool verifyLuid(LUID d3dLuid) {
        CUdevice cuDev = 0;
        if (cuCtxGetDevice(&cuDev) != CUDA_SUCCESS) {
            return fail("No active CUDA context on render thread");
        }
        char cuLuid[8]{};
        unsigned int nodeMask = 0;
        if (cuDeviceGetLuid(cuLuid, &nodeMask, cuDev) != CUDA_SUCCESS) {
            return fail("cuDeviceGetLuid failed");
        }
        LUID cudaLuid{};
        std::memcpy(&cudaLuid, cuLuid, sizeof(LUID));
        if (cudaLuid.LowPart != d3dLuid.LowPart || cudaLuid.HighPart != d3dLuid.HighPart) {
            return fail("CUDA device LUID does not match D3D12 adapter LUID");
        }
        return true;
    }

    bool ensureResources(ID3D12Device* device, LUID luid, int w, int h) {
        CUcontext currentCtx = nullptr;
        if (cuCtxGetCurrent(&currentCtx) != CUDA_SUCCESS || !currentCtx) {
            return fail("No active CUDA context on render thread");
        }
        if (active && boundDevice == device && boundContext == currentCtx && width == w &&
            height == h) {
            return true;
        }
        release();
        if (!device) return fail("D3D12 device not initialized");
        if (!verifyLuid(luid)) return false;

        const UINT64 bytes = static_cast<UINT64>(w) * h * 16ULL;
        if (!input.create(device, bytes, D3D12_RESOURCE_STATE_COMMON) ||
            !output.create(device, bytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)) {
            release();
            return fail("Create/import shared CUDA-D3D12 input/output buffers failed");
        }

        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3dFence))) ||
            FAILED(device->CreateSharedHandle(d3dFence.Get(), nullptr, GENERIC_ALL, nullptr,
                                              &fenceHandle))) {
            release();
            return fail("Create/share D3D12 fence failed");
        }

        CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC semDesc{};
        semDesc.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE;
        semDesc.handle.win32.handle = fenceHandle;
        if (cuImportExternalSemaphore(&cuSem, &semDesc) != CUDA_SUCCESS) {
            release();
            return fail("cuImportExternalSemaphore failed");
        }

        boundDevice = device;
        boundContext = currentCtx;
        width = w;
        height = h;
        fenceValue = 0;
        active = true;
        writeDiagnosticLog("CudaD3D12Bridge initialized (" + std::to_string(w) + "x" +
                           std::to_string(h) + ")");
        return true;
    }

    bool ensureRefBuffer() {
        if (refInput.d3d) return true;
        const UINT64 bytes = static_cast<UINT64>(width) * height * 16ULL;
        if (!refInput.create(boundDevice, bytes, D3D12_RESOURCE_STATE_COMMON)) {
            refInput.release(true);
            return fail("Create/import shared CUDA-D3D12 reference buffer failed");
        }
        return true;
    }

    bool ensureNvofBuffers(int tw, int th) {
        if (nvofTW == tw && nvofTH == th && proxyRgba8[0].d3d && proxyRgba8[1].d3d &&
            fwdSparse.d3d && bwdSparse.d3d && fwdCost.d3d && bwdCost.d3d) {
            return true;
        }
        releaseNvofBuffers(true);
        const UINT64 proxyBytes = static_cast<UINT64>(tw) * th * 4ULL;
        const UINT64 maxSw = static_cast<UINT64>((tw + 1) / 2);
        const UINT64 maxSh = static_cast<UINT64>((th + 1) / 2);
        const UINT64 sparseBytes = std::max<UINT64>(64ULL, maxSw * maxSh * 4ULL);
        const UINT64 costBytes = std::max<UINT64>(64ULL, ((maxSw * maxSh + 3ULL) / 4ULL) * 4ULL);

        if (!proxyRgba8[0].create(boundDevice, proxyBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !proxyRgba8[1].create(boundDevice, proxyBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !fwdSparse.create(boundDevice, sparseBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !bwdSparse.create(boundDevice, sparseBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !fwdCost.create(boundDevice, costBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !bwdCost.create(boundDevice, costBytes, D3D12_RESOURCE_STATE_COMMON)) {
            releaseNvofBuffers(true);
            return fail("Create/import shared CUDA-D3D12 NVOF buffers failed");
        }
        nvofTW = tw;
        nvofTH = th;
        currProxyIdx = 0;
        invalidatePrevProxy();
        return true;
    }

    bool canReusePrev(double time, double frameStep, int w, int h,
                      const Feature18Settings& settings, bool resetHistory,
                      FlowMethod flowMethod = FlowMethod::Nvidia,
                      int flowQuality = -1) const noexcept {
        if (resetHistory || !prevProxyValid) return false;
        const auto [tw, th] = computeInferenceExtent(w, h, settings.inferenceScalePercent);
        return lastProxyW == w && lastProxyH == h && lastProxyTW == tw && lastProxyTH == th &&
               std::abs(time - lastProxyTime - frameStep) < 1e-6 &&
               lastProxyEncoding == settings.inputEncoding &&
               lastProxyPaperWhite == settings.paperWhiteScale &&
               lastProxyRefWhite == settings.referenceWhiteNits &&
               lastProxyPeak == settings.peakNits &&
               lastProxyPremult == settings.premultiplied &&
               lastProxyFlowMethod == flowMethod &&
               (flowQuality < 0 || lastProxyFlowQuality == flowQuality);
    }

    void recordProxyMetadata(double time, int w, int h, int tw, int th,
                             const Feature18Settings& settings, FlowMethod flowMethod,
                             int flowQuality) noexcept {
        prevProxyValid = true;
        lastProxyTime = time;
        lastProxyW = w;
        lastProxyH = h;
        lastProxyTW = tw;
        lastProxyTH = th;
        lastProxyEncoding = settings.inputEncoding;
        lastProxyPaperWhite = settings.paperWhiteScale;
        lastProxyRefWhite = settings.referenceWhiteNits;
        lastProxyPeak = settings.peakNits;
        lastProxyPremult = settings.premultiplied;
        lastProxyFlowMethod = flowMethod;
        lastProxyFlowQuality = flowQuality;
    }
};

CudaD3D12Bridge::CudaD3D12Bridge() : impl_(std::make_unique<Impl>()) {}
CudaD3D12Bridge::~CudaD3D12Bridge() = default;
void CudaD3D12Bridge::reset() { impl_->release(); }
bool CudaD3D12Bridge::isActive() const noexcept { return impl_->active; }
const std::string& CudaD3D12Bridge::lastError() const noexcept { return impl_->lastError; }

bool CudaD3D12Bridge::canReusePrevProxy(double time, double frameStep, int width, int height,
                                        const Feature18Settings& settings, bool resetHistory,
                                        FlowMethod flowMethod, int flowQuality) const noexcept {
    return impl_->canReusePrev(time, frameStep, width, height, settings, resetHistory, flowMethod,
                               flowQuality);
}

bool CudaD3D12Bridge::process(Feature18Runtime& runtime, CUstream stream, CUdeviceptr srcPtr,
                              int srcRowBytes, CUdeviceptr dstPtr, int dstRowBytes, int width,
                              int height, const Feature18Settings& settings,
                              const NeuralPostOptions& postOptions, bool resetHistory,
                              const float* motionTopLeft, const float* motionConfidenceTopLeft,
                              RuntimeTimings* timings, const CudaBridgeNvofRequest* nvofReq,
                              const GpuTemporalInput* gpuTemporal,
                              const GpuFrameCacheKey* cacheKey) {
    if (!isDevicePointer(srcPtr) || !isDevicePointer(dstPtr)) {
        return impl_->fail("Source or destination pointer is not a CUDA device pointer");
    }
    if (srcRowBytes < 0 || dstRowBytes < 0) {
        return impl_->fail("Negative CUDA row pitch not supported on direct bridge");
    }
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 16ULL;
    if (static_cast<std::size_t>(srcRowBytes) < rowBytes ||
        static_cast<std::size_t>(dstRowBytes) < rowBytes) {
        return impl_->fail("CUDA row pitch smaller than RGBA float row width");
    }

    // Ensure Feature18Runtime has created its D3D12 device before importing shared handles
    if (!runtime.deviceForPostprocessing() && !runtime.ensureDevice()) {
        return impl_->fail("Failed to initialize D3D12 device: " + runtime.lastError());
    }
    ID3D12Device* dev = runtime.deviceForPostprocessing();
    if (!dev) {
        return impl_->fail("D3D12 device unavailable");
    }

    if (!impl_->ensureResources(dev, runtime.adapterLuid(), width, height)) {
        return false;
    }

    auto copyDev2D = [&](CUdeviceptr src, std::size_t srcPitch, CUdeviceptr dst,
                         std::size_t dstPitch) -> bool {
        CUDA_MEMCPY2D copy{};
        copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        copy.srcDevice = src;
        copy.srcPitch = srcPitch;
        copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
        copy.dstDevice = dst;
        copy.dstPitch = dstPitch;
        copy.WidthInBytes = rowBytes;
        copy.Height = static_cast<std::size_t>(height);
        return cuMemcpy2DAsync(&copy, stream) == CUDA_SUCCESS;
    };

    auto signalSem = [&](std::uint64_t val) -> bool {
        CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sigParams{};
        sigParams.params.fence.value = val;
        return cuSignalExternalSemaphoresAsync(&impl_->cuSem, &sigParams, 1, stream) ==
               CUDA_SUCCESS;
    };

    auto waitSem = [&](std::uint64_t val) -> bool {
        CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS waitParams{};
        waitParams.params.fence.value = val;
        return cuWaitExternalSemaphoresAsync(&impl_->cuSem, &waitParams, 1, stream) == CUDA_SUCCESS;
    };

    // Fast path: full GPU Pass-Suffix Cache hit (paused same-frame parameter tweak)
    // Skips reference upload, Phase A proxy encoding, Phase B flow, and ALL NGX passes!
    const bool fullCacheHit =
        (cacheKey && cacheKey->valid && runtime.canHitGpuPassCache(*cacheKey, settings, resetHistory));

    const bool useGpuLaminar =
        (!fullCacheHit && nvofReq && nvofReq->enabled &&
         (nvofReq->method == FlowMethod::LaminarDis ||
          nvofReq->method == FlowMethod::LaminarCpmLk));
    const bool useGpuNvof =
        (!fullCacheHit && nvofReq && nvofReq->enabled && nvofReq->method == FlowMethod::Nvidia &&
         nvofReq->opticalFlow != nullptr);

    if (useGpuLaminar) {
        const auto [tw, th] = computeInferenceExtent(width, height, settings.inferenceScalePercent);
        const bool reusePrev = impl_->canReusePrev(nvofReq->time, nvofReq->frameStep, width, height,
                                                   settings, resetHistory, nvofReq->method,
                                                   nvofReq->laminarQuality);
        const bool needUploadRef =
            nvofReq->hasPrevFrame && !reusePrev && nvofReq->refPtr != 0 &&
            nvofReq->refRowBytes >= static_cast<int>(rowBytes) && isDevicePointer(nvofReq->refPtr);
        if (needUploadRef) {
            if (!impl_->ensureRefBuffer()) return false;
            if (!copyDev2D(nvofReq->refPtr, static_cast<std::size_t>(nvofReq->refRowBytes),
                           impl_->refInput.cuPtr, rowBytes)) {
                return impl_->fail("cuMemcpy2DAsync (ref -> shared refInput for Laminar) failed");
            }
        }
        if (!copyDev2D(srcPtr, static_cast<std::size_t>(srcRowBytes), impl_->input.cuPtr,
                       rowBytes)) {
            return impl_->fail("cuMemcpy2DAsync (src -> shared input for Laminar) failed");
        }

        const std::uint64_t s1 = ++impl_->fenceValue;
        const std::uint64_t s2 = ++impl_->fenceValue;
        if (!signalSem(s1)) return impl_->fail("cuSignalExternalSemaphoresAsync (Laminar S1) failed");

        GpuLaminarInput lamIn{};
        lamIn.enabled = true;
        lamIn.useCpmLk = (nvofReq->method == FlowMethod::LaminarCpmLk);
        lamIn.quality = nvofReq->laminarQuality;
        lamIn.sharedRefInput = needUploadRef ? impl_->refInput.d3d.Get() : nullptr;
        lamIn.hasPrevFrame = nvofReq->hasPrevFrame;
        lamIn.reusePrev = reusePrev;

        if (!runtime.processGpuBuffers(impl_->input.d3d.Get(), impl_->output.d3d.Get(), width,
                                       height, settings, resetHistory, postOptions,
                                       impl_->d3dFence.Get(), s1, s2, false, nullptr, nullptr,
                                       timings, nullptr, gpuTemporal, cacheKey, false, &lamIn)) {
            return impl_->fail("Feature18Runtime::processGpuBuffers (Laminar) failed: " +
                               runtime.lastError());
        }

        if (!waitSem(s2)) return impl_->fail("cuWaitExternalSemaphoresAsync (Laminar S2) failed");
        if (!copyDev2D(impl_->output.cuPtr, rowBytes, dstPtr,
                       static_cast<std::size_t>(dstRowBytes))) {
            return impl_->fail("cuMemcpy2DAsync (shared output -> dst for Laminar) failed");
        }

        impl_->recordProxyMetadata(nvofReq->time, width, height, tw, th, settings, nvofReq->method,
                                   nvofReq->laminarQuality);
        return true;
    }

    if (useGpuNvof) {
        const auto [tw, th] = computeInferenceExtent(width, height, settings.inferenceScalePercent);
        if (!impl_->ensureNvofBuffers(tw, th)) {
            return false;
        }
        const bool reusePrev = impl_->canReusePrev(nvofReq->time, nvofReq->frameStep, width, height,
                                                   settings, resetHistory, FlowMethod::Nvidia,
                                                   nvofReq->quality);
        const bool needUploadRef =
            nvofReq->hasPrevFrame && !reusePrev && nvofReq->refPtr != 0 &&
            nvofReq->refRowBytes >= static_cast<int>(rowBytes) && isDevicePointer(nvofReq->refPtr);
        if (needUploadRef) {
            if (!impl_->ensureRefBuffer()) return false;
            if (!copyDev2D(nvofReq->refPtr, static_cast<std::size_t>(nvofReq->refRowBytes),
                           impl_->refInput.cuPtr, rowBytes)) {
                return impl_->fail("cuMemcpy2DAsync (ref -> shared refInput) failed");
            }
        }
        if (!copyDev2D(srcPtr, static_cast<std::size_t>(srcRowBytes), impl_->input.cuPtr,
                       rowBytes)) {
            return impl_->fail("cuMemcpy2DAsync (src -> shared input) failed");
        }

        const std::uint64_t s1 = ++impl_->fenceValue;
        const std::uint64_t s2 = ++impl_->fenceValue;
        if (!signalSem(s1)) return impl_->fail("cuSignalExternalSemaphoresAsync (S1) failed");

        const int currIdx = impl_->currProxyIdx;
        const int prevIdx = 1 - currIdx;

        // Phase A (D3D12): Encode current (and ref on seek) -> proxyFull/input -> pack flat ABGR8
        if (!runtime.prepareGpuProxyPhaseA(
                impl_->input.d3d.Get(), needUploadRef ? impl_->refInput.d3d.Get() : nullptr,
                impl_->proxyRgba8[static_cast<std::size_t>(currIdx)].d3d.Get(),
                needUploadRef ? impl_->proxyRgba8[static_cast<std::size_t>(prevIdx)].d3d.Get()
                              : nullptr,
                width, height, settings, postOptions, impl_->d3dFence.Get(), s1, s2)) {
            return impl_->fail("prepareGpuProxyPhaseA failed: " + runtime.lastError());
        }

        const bool runNvof = nvofReq->hasPrevFrame && (reusePrev || needUploadRef);
        GpuSparseNvofInput sparseIn{};
        std::uint64_t phaseCWait = s2;

        if (runNvof) {
            // Phase B (CUDA stream): Async GPU NVOF directly on VRAM proxies -> sparse VRAM output
            if (!waitSem(s2)) return impl_->fail("cuWaitExternalSemaphoresAsync (S2) failed");

            NvofSparseGpuOutput nvofOut{};
            nvofOut.fwdSparsePtr = static_cast<std::uint64_t>(impl_->fwdSparse.cuPtr);
            nvofOut.bwdSparsePtr = static_cast<std::uint64_t>(impl_->bwdSparse.cuPtr);
            nvofOut.fwdCostPtr = static_cast<std::uint64_t>(impl_->fwdCost.cuPtr);
            nvofOut.bwdCostPtr = static_cast<std::uint64_t>(impl_->bwdCost.cuPtr);
            try {
                nvofReq->opticalFlow->estimateGpuSparse(
                    reinterpret_cast<CUctx_st*>(impl_->boundContext),
                    reinterpret_cast<CUstream_st*>(stream),
                    static_cast<std::uint64_t>(
                        impl_->proxyRgba8[static_cast<std::size_t>(currIdx)].cuPtr),
                    static_cast<std::uint64_t>(
                        impl_->proxyRgba8[static_cast<std::size_t>(prevIdx)].cuPtr),
                    tw, th, nvofReq->quality, nvofOut);
            } catch (const std::exception& err) {
                return impl_->fail(std::string("GPU NVOF estimateGpuSparse failed: ") + err.what());
            }

            const std::uint64_t s3 = ++impl_->fenceValue;
            if (!signalSem(s3)) return impl_->fail("cuSignalExternalSemaphoresAsync (S3) failed");

            sparseIn.fwdSparse = impl_->fwdSparse.d3d.Get();
            sparseIn.bwdSparse = nvofOut.bidirectional ? impl_->bwdSparse.d3d.Get() : nullptr;
            sparseIn.fwdCost = nvofOut.costEnabled ? impl_->fwdCost.d3d.Get() : nullptr;
            sparseIn.bwdCost =
                (nvofOut.bidirectional && nvofOut.costEnabled) ? impl_->bwdCost.d3d.Get() : nullptr;
            sparseIn.grid = nvofOut.grid;
            sparseIn.bidirectional = nvofOut.bidirectional;
            sparseIn.costEnabled = nvofOut.costEnabled;
            phaseCWait = s3;
        }

        // Phase C (D3D12): DensifyNvofToMotion -> DLSSNR -> Detail/Upsample -> [Temporal] -> Composite
        const std::uint64_t s4 = ++impl_->fenceValue;
        if (!runtime.processGpuBuffers(impl_->input.d3d.Get(), impl_->output.d3d.Get(), width,
                                       height, settings, resetHistory, postOptions,
                                       impl_->d3dFence.Get(), phaseCWait, s4, false, nullptr,
                                       nullptr, timings, runNvof ? &sparseIn : nullptr, gpuTemporal,
                                       cacheKey, true)) {
            return impl_->fail("Feature18Runtime::processGpuBuffers (Phase C) failed: " +
                               runtime.lastError());
        }

        // Phase D (CUDA stream): Wait S4 -> copy output VRAM -> Resolve dst
        if (!waitSem(s4)) return impl_->fail("cuWaitExternalSemaphoresAsync (S4) failed");
        if (!copyDev2D(impl_->output.cuPtr, rowBytes, dstPtr,
                       static_cast<std::size_t>(dstRowBytes))) {
            return impl_->fail("cuMemcpy2DAsync (shared output -> dst) failed");
        }

        // Advance ping-pong slot so current proxy becomes next frame's previous proxy
        impl_->currProxyIdx = prevIdx;
        impl_->recordProxyMetadata(nvofReq->time, width, height, tw, th, settings,
                                   FlowMethod::Nvidia, nvofReq->quality);
        return true;
    }

    // Standard 1-stage zero-copy path (Flow=None, or GPU Pass-Suffix Cache hit!)
    if (!fullCacheHit) {
        impl_->invalidatePrevProxy();
    }
    if (!copyDev2D(srcPtr, static_cast<std::size_t>(srcRowBytes), impl_->input.cuPtr, rowBytes)) {
        return impl_->fail("cuMemcpy2DAsync (src -> shared input) failed");
    }

    const std::uint64_t waitVal = ++impl_->fenceValue;
    const std::uint64_t signalVal = ++impl_->fenceValue;
    if (!signalSem(waitVal)) {
        return impl_->fail("cuSignalExternalSemaphoresAsync failed");
    }

    if (!runtime.processGpuBuffers(impl_->input.d3d.Get(), impl_->output.d3d.Get(), width, height,
                                   settings, resetHistory, postOptions, impl_->d3dFence.Get(),
                                   waitVal, signalVal, false, motionTopLeft,
                                   motionConfidenceTopLeft, timings, nullptr, gpuTemporal, cacheKey,
                                   false)) {
        return impl_->fail("Feature18Runtime::processGpuBuffers failed: " + runtime.lastError());
    }

    if (!waitSem(signalVal)) {
        return impl_->fail("cuWaitExternalSemaphoresAsync failed");
    }

    if (!copyDev2D(impl_->output.cuPtr, rowBytes, dstPtr, static_cast<std::size_t>(dstRowBytes))) {
        return impl_->fail("cuMemcpy2DAsync (shared output -> dst) failed");
    }
    return true;
}

}  // namespace resolve_dlss5
