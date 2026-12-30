// SPDX-License-Identifier: GPL-3.0-only
#include "OpticalFlow.h"

#include <Windows.h>
#include <cuda.h>
#include <d3d12.h>
#include <nvOpticalFlowCuda.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>

#include "AmdFlow.h"
#include "ColorPipeline.h"
#include "LaminarFlow.h"
#include "ParallelRows.h"

namespace resolve_dlss5 {
namespace {
void checkCu(CUresult status, const char* operation) {
    if (status != CUDA_SUCCESS)
        throw std::runtime_error(std::string(operation) + " failed (CUDA " +
                                 std::to_string(status) + ")");
}
void checkOf(NV_OF_STATUS status, const char* operation) {
    if (status != NV_OF_SUCCESS)
        throw std::runtime_error(std::string(operation) + " failed (NVOF " +
                                 std::to_string(status) + ")");
}
void extent(std::size_t count, int w, int h) {
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || count != static_cast<std::size_t>(w) * h * 4)
        throw std::invalid_argument("Invalid optical flow image extent");
}
struct ContextScope {
    explicit ContextScope(CUcontext context) {
        checkCu(cuCtxPushCurrent(context), "Push optical flow context");
    }
    ~ContextScope() {
        CUcontext previous = nullptr;
        cuCtxPopCurrent(&previous);
    }
};

bool waitCuEventBounded(CUevent ev, DWORD timeoutMs = 5000) noexcept {
    if (!ev) return true;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    int spins = 0;
    for (;;) {
        const CUresult q = cuEventQuery(ev);
        if (q == CUDA_SUCCESS) return true;
        if (q != CUDA_ERROR_NOT_READY) return false;
        if (GetTickCount64() >= deadline) return false;
        if (spins < 16) {
            ++spins;
            Sleep(0);
        } else {
            Sleep(1);
        }
    }
}

struct DeferredNvofCleanup {
    CUcontext ctx = nullptr;
    CUevent doneEvent = nullptr;
    bool doneRecorded = false;
    NV_OF_CUDA_API_FUNCTION_LIST api{};
    NvOFHandle handle = nullptr;
    std::array<NvOFGPUBufferHandle, 6> buffers{};
    HMODULE module = nullptr;
};

// Heap-allocated immortal containers avoid FreeLibrary / CUDA calls under DllMain loader lock.
std::mutex& deferredNvofMutex() noexcept {
    static auto* m = new std::mutex();
    return *m;
}

std::vector<DeferredNvofCleanup>& deferredNvofQueue() noexcept {
    static auto* q = new std::vector<DeferredNvofCleanup>();
    return *q;
}

void destroyNvofInCurrentContext(DeferredNvofCleanup& item) noexcept {
    if (item.doneEvent) {
        if (item.doneRecorded) {
            waitCuEventBounded(item.doneEvent, 5000);
        }
        cuEventDestroy(item.doneEvent);
        item.doneEvent = nullptr;
        item.doneRecorded = false;
    }
    for (auto& buf : item.buffers) {
        if (buf && item.api.nvOFDestroyGPUBufferCuda) {
            item.api.nvOFDestroyGPUBufferCuda(buf);
        }
        buf = nullptr;
    }
    if (item.handle && item.api.nvOFDestroy) {
        item.api.nvOFDestroy(item.handle);
        item.handle = nullptr;
    }
    if (item.module) {
        FreeLibrary(item.module);
        item.module = nullptr;
    }
}

void enqueueDeferredNvofCleanup(DeferredNvofCleanup&& entry) noexcept {
    if (!entry.ctx) return;
    try {
        std::scoped_lock lock(deferredNvofMutex());
        deferredNvofQueue().push_back(std::move(entry));
    } catch (...) {
    }
}

void drainDeferredNvofCleanups(CUcontext currentCtx) noexcept {
    if (!currentCtx) return;
    std::vector<DeferredNvofCleanup> ready;
    {
        std::scoped_lock lock(deferredNvofMutex());
        auto& q = deferredNvofQueue();
        auto it = q.begin();
        while (it != q.end()) {
            if (it->ctx == currentCtx) {
                ready.push_back(std::move(*it));
                it = q.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& item : ready) {
        destroyNvofInCurrentContext(item);
    }
}

CUdevice selectCudaDeviceByLuid(bool hasLuid, LUID targetLuid) {
    int count = 0;
    checkCu(cuDeviceGetCount(&count), "Query CUDA device count");
    if (count <= 0) throw std::runtime_error("No CUDA device available for optical flow");
    if (hasLuid) {
        for (int i = 0; i < count; ++i) {
            CUdevice cand = 0;
            if (cuDeviceGet(&cand, i) != CUDA_SUCCESS) continue;
            char cuLuid[8]{};
            unsigned int nodeMask = 0;
            if (cuDeviceGetLuid(cuLuid, &nodeMask, cand) == CUDA_SUCCESS) {
                LUID luid{};
                std::memcpy(&luid, cuLuid, sizeof(LUID));
                if (luid.LowPart == targetLuid.LowPart && luid.HighPart == targetLuid.HighPart) {
                    return cand;
                }
            }
        }
    }
    CUdevice device = 0;
    checkCu(cuDeviceGet(&device, 0), "Select optical flow CUDA device");
    return device;
}
}  // namespace

MotionField adaptExternalMotion(std::span<const float> rgba, int w, int h, const FlowSettings& s) {
    extent(rgba.size(), w, h);
    if (s.xChannel < 0 || s.xChannel > 3 || s.yChannel < 0 || s.yChannel > 3 ||
        s.xChannel == s.yChannel || !std::isfinite(s.scaleX) || !std::isfinite(s.scaleY))
        throw std::invalid_argument("Invalid external motion channel/scale");
    MotionField result(static_cast<std::size_t>(w) * h * 2);
    std::atomic<bool> invalid{false};
    parallelRows(h, static_cast<std::size_t>(w) * h, [&](int y) noexcept {
        for (int x = 0; x < w; ++x) {
            const auto input = (static_cast<std::size_t>(h - 1 - y) * w + x) * 4;
            const auto output = (static_cast<std::size_t>(y) * w + x) * 2;
            const float vx =
                rgba[input + s.xChannel] * s.scaleX * (s.units == FlowUnits::Normalized ? w : 1);
            const float vy = rgba[input + s.yChannel] * s.scaleY *
                             (s.units == FlowUnits::Normalized ? h : 1) * (s.yUp ? -1.f : 1.f);
            if (!std::isfinite(vx) || !std::isfinite(vy) || std::abs(vx) > 65504 ||
                std::abs(vy) > 65504) {
                invalid.store(true, std::memory_order_relaxed);
                return;
            }
            result[output] = vx;
            result[output + 1] = vy;
        }
    });
    if (invalid.load(std::memory_order_relaxed)) {
        throw std::invalid_argument(
            "External motion contains non-finite or FP16-incompatible values");
    }
    return result;
}

std::vector<unsigned char> makeFlowProxy(std::span<const float> rgba, int w, int h,
                                         const Feature18Settings& s) {
    extent(rgba.size(), w, h);
    std::vector<unsigned char> result(rgba.size());
    parallelRows(h, static_cast<std::size_t>(w) * h, [&](int y) noexcept {
        for (int x = 0; x < w; ++x) {
            const auto i = (static_cast<std::size_t>(h - 1 - y) * w + x) * 4;
            Rgb rgb{rgba[i], rgba[i + 1], rgba[i + 2]};
            if (s.premultiplied)
                for (float& value : rgb)
                    value =
                        std::isfinite(rgba[i + 3]) && rgba[i + 3] > 1e-6f ? value / rgba[i + 3] : 0;
            const auto pixel = quantizeNeuralProxy(encodeNeuralProxy(rgb, s));
            const auto dst = (static_cast<std::size_t>(y) * w + x) * 4;
            result[dst + 0] = pixel[0];
            result[dst + 1] = pixel[1];
            result[dst + 2] = pixel[2];
            result[dst + 3] = pixel[3];
        }
    });
    return result;
}

struct OpticalFlow::Impl {
    // CPU-fallback NVOF state (uses LUID-matched CUDA primary context + dedicated stream)
    HMODULE module = nullptr;
    CUdevice cpuDevice = 0;
    bool cpuUsesPrimaryCtx = false;
    CUcontext context = nullptr;
    CUstream cpuStream = nullptr;
    NvOFHandle handle = nullptr;
    NV_OF_CUDA_API_FUNCTION_LIST api{};
    NvOFGPUBufferHandle input = nullptr, reference = nullptr;
    NvOFGPUBufferHandle output = nullptr, backwardOutput = nullptr;
    NvOFGPUBufferHandle cost = nullptr, backwardCost = nullptr;
    bool bidirectional = false;
    bool costEnabled = false;
    int width = 0, height = 0, quality = 0, grid = 4;
    std::vector<float> confidence;
    AmdFlow amd;
    LaminarFlow laminar;
    LUID sharedAdapterLuid{};
    bool hasSharedAdapterLuid = false;

    // Cached CPU flow proxy from previous frame to avoid recomputing makeFlowProxy twice
    std::uint64_t cachedProxyHash = 0;
    int cachedProxyW = 0, cachedProxyH = 0;
    std::vector<unsigned char> cachedProxy;
    FlowMethod lastCpuMethod = FlowMethod::None;
    int lastLaminarQuality = -1;

    // GPU-native async NVOF state (borrows caller's CUDA context + CUstream)
    HMODULE gpuModule = nullptr;
    CUcontext gpuContext = nullptr;
    CUevent gpuDoneEvent = nullptr;
    bool gpuDoneRecorded = false;
    NvOFHandle gpuHandle = nullptr;
    NV_OF_CUDA_API_FUNCTION_LIST gpuApi{};
    NvOFGPUBufferHandle gpuInput = nullptr, gpuReference = nullptr;
    NvOFGPUBufferHandle gpuOutput = nullptr, gpuBackwardOutput = nullptr;
    NvOFGPUBufferHandle gpuCost = nullptr, gpuBackwardCost = nullptr;
    bool gpuBidirectional = false;
    bool gpuCostEnabled = false;
    int gpuWidth = 0, gpuHeight = 0, gpuQuality = 0, gpuGrid = 4;

    ~Impl() {
        destroy();
        destroyGpu();
    }

    void destroyGpu() noexcept {
        CUcontext currentCtx = nullptr;
        const bool hasCurrentCtx =
            (cuCtxGetCurrent(&currentCtx) == CUDA_SUCCESS) && (currentCtx != nullptr);
        const bool sameCtx = gpuContext != nullptr && hasCurrentCtx && currentCtx == gpuContext;
        const bool hasResources = gpuDoneEvent || gpuHandle || gpuInput || gpuReference ||
                                  gpuOutput || gpuBackwardOutput || gpuCost || gpuBackwardCost ||
                                  gpuModule;

        if (sameCtx) {
            DeferredNvofCleanup local{};
            local.ctx = gpuContext;
            local.doneEvent = gpuDoneEvent;
            local.doneRecorded = gpuDoneRecorded;
            local.api = gpuApi;
            local.handle = gpuHandle;
            local.buffers = {gpuInput,          gpuReference, gpuOutput,
                             gpuBackwardOutput, gpuCost,      gpuBackwardCost};
            local.module = gpuModule;
            destroyNvofInCurrentContext(local);
        } else if (gpuContext != nullptr && hasResources) {
            // Off-context (e.g. Resolve UI thread): defer buffer/session teardown AND keep
            // gpuModule loaded until drained on gpuContext or plugin unload.
            DeferredNvofCleanup deferred{};
            deferred.ctx = gpuContext;
            deferred.doneEvent = gpuDoneEvent;
            deferred.doneRecorded = gpuDoneRecorded;
            deferred.api = gpuApi;
            deferred.handle = gpuHandle;
            deferred.buffers = {gpuInput,          gpuReference, gpuOutput,
                                gpuBackwardOutput, gpuCost,      gpuBackwardCost};
            deferred.module = gpuModule;
            enqueueDeferredNvofCleanup(std::move(deferred));
        } else if (gpuModule) {
            FreeLibrary(gpuModule);
        }

        gpuInput = gpuReference = gpuOutput = gpuBackwardOutput = gpuCost = gpuBackwardCost =
            nullptr;
        gpuHandle = nullptr;
        gpuDoneEvent = nullptr;
        gpuDoneRecorded = false;
        gpuContext = nullptr;
        gpuApi = {};
        gpuBidirectional = false;
        gpuCostEnabled = false;
        gpuModule = nullptr;
        gpuWidth = gpuHeight = gpuQuality = 0;

        if (hasCurrentCtx) {
            drainDeferredNvofCleanups(currentCtx);
        }
    }

    void initializeGpu(CUcontext callerCtx, int w, int h, int q) {
        destroyGpu();
        if (!callerCtx) throw std::runtime_error("GPU NVOF requires an active CUDA context");
        drainDeferredNvofCleanups(callerCtx);
        gpuContext = callerCtx;
        try {
            checkCu(cuEventCreate(&gpuDoneEvent, CU_EVENT_DISABLE_TIMING),
                    "Create GPU NVOF completion event");
            gpuModule = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!gpuModule)
                throw std::runtime_error("NVIDIA optical flow driver nvofapi64.dll unavailable");
            using Create = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_CUDA_API_FUNCTION_LIST*);
            const auto create =
                reinterpret_cast<Create>(GetProcAddress(gpuModule, "NvOFAPICreateInstanceCuda"));
            if (!create) throw std::runtime_error("NVOF CUDA API unavailable");
            checkOf(create(NV_OF_API_VERSION, &gpuApi), "Load GPU NVOF CUDA API");
            checkOf(gpuApi.nvCreateOpticalFlowCuda(callerCtx, &gpuHandle), "Create GPU NVOF");

            uint32_t count = 0;
            checkOf(gpuApi.nvOFGetCaps(gpuHandle, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, nullptr,
                                       &count),
                    "Query GPU NVOF grid count");
            std::vector<uint32_t> supported(count);
            checkOf(gpuApi.nvOFGetCaps(gpuHandle, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES,
                                       supported.data(), &count),
                    "Query GPU NVOF grids");
            gpuGrid = q >= 4 ? 2 : 4;
            if (std::find(supported.begin(), supported.end(), static_cast<uint32_t>(gpuGrid)) ==
                supported.end()) {
                throw std::runtime_error(
                    "Selected NVOF quality grid unsupported; select another quality explicitly");
            }

            auto tryInit = [&](bool tryCost) -> bool {
                NV_OF_INIT_PARAMS init{};
                init.width = static_cast<uint32_t>(w);
                init.height = static_cast<uint32_t>(h);
                init.outGridSize = static_cast<NV_OF_OUTPUT_VECTOR_GRID_SIZE>(gpuGrid);
                init.mode = NV_OF_MODE_OPTICALFLOW;
                init.perfLevel = q == 1
                                     ? NV_OF_PERF_LEVEL_FAST
                                     : (q == 2 || q == 4 ? NV_OF_PERF_LEVEL_MEDIUM
                                                         : NV_OF_PERF_LEVEL_SLOW);
                init.enableOutputCost = tryCost ? NV_OF_TRUE : NV_OF_FALSE;
                return gpuApi.nvOFInit(gpuHandle, &init) == NV_OF_SUCCESS;
            };

            // Fast (q==1): single forward pass + cost; Balanced+ (q>=2): bidirectional + cost.
            gpuBidirectional = (q >= 2);
            if (tryInit(true)) {
                gpuCostEnabled = true;
            } else {
                NV_OF_INIT_PARAMS init{};
                init.width = static_cast<uint32_t>(w);
                init.height = static_cast<uint32_t>(h);
                init.outGridSize = static_cast<NV_OF_OUTPUT_VECTOR_GRID_SIZE>(gpuGrid);
                init.mode = NV_OF_MODE_OPTICALFLOW;
                init.perfLevel = q == 1
                                     ? NV_OF_PERF_LEVEL_FAST
                                     : (q == 2 || q == 4 ? NV_OF_PERF_LEVEL_MEDIUM
                                                         : NV_OF_PERF_LEVEL_SLOW);
                checkOf(gpuApi.nvOFInit(gpuHandle, &init), "Initialize GPU NVOF profile");
                gpuCostEnabled = false;
            }

            NV_OF_BUFFER_DESCRIPTOR desc{};
            desc.width = static_cast<uint32_t>(w);
            desc.height = static_cast<uint32_t>(h);
            desc.bufferFormat = NV_OF_BUFFER_FORMAT_ABGR8;
            desc.bufferUsage = NV_OF_BUFFER_USAGE_INPUT;
            checkOf(gpuApi.nvOFCreateGPUBufferCuda(gpuHandle, &desc,
                                                   NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR, &gpuInput),
                    "Allocate GPU NVOF input");
            checkOf(gpuApi.nvOFCreateGPUBufferCuda(
                        gpuHandle, &desc, NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR, &gpuReference),
                    "Allocate GPU NVOF reference");

            const uint32_t sw = static_cast<uint32_t>((w + gpuGrid - 1) / gpuGrid);
            const uint32_t sh = static_cast<uint32_t>((h + gpuGrid - 1) / gpuGrid);
            desc.width = sw;
            desc.height = sh;
            desc.bufferFormat = NV_OF_BUFFER_FORMAT_SHORT2;
            desc.bufferUsage = NV_OF_BUFFER_USAGE_OUTPUT;
            checkOf(gpuApi.nvOFCreateGPUBufferCuda(gpuHandle, &desc,
                                                   NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR, &gpuOutput),
                    "Allocate GPU NVOF output");
            if (gpuBidirectional) {
                checkOf(gpuApi.nvOFCreateGPUBufferCuda(gpuHandle, &desc,
                                                       NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR,
                                                       &gpuBackwardOutput),
                        "Allocate GPU NVOF backward output");
            }
            if (gpuCostEnabled) {
                desc.bufferFormat = NV_OF_BUFFER_FORMAT_UINT8;
                desc.bufferUsage = NV_OF_BUFFER_USAGE_COST;
                checkOf(gpuApi.nvOFCreateGPUBufferCuda(gpuHandle, &desc,
                                                       NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR, &gpuCost),
                        "Allocate GPU NVOF cost");
                if (gpuBidirectional) {
                    checkOf(gpuApi.nvOFCreateGPUBufferCuda(gpuHandle, &desc,
                                                           NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR,
                                                           &gpuBackwardCost),
                            "Allocate GPU NVOF backward cost");
                }
            }
            gpuWidth = w;
            gpuHeight = h;
            gpuQuality = q;
        } catch (...) {
            destroyGpu();
            throw;
        }
    }

    void executeGpuSparse(CUcontext callerCtx, CUstream stream, CUdeviceptr currRgba8,
                          CUdeviceptr prevRgba8, int w, int h, int q, NvofSparseGpuOutput& out) {
        drainDeferredNvofCleanups(callerCtx);
        if (!gpuHandle || gpuContext != callerCtx || gpuWidth != w || gpuHeight != h ||
            gpuQuality != q) {
            initializeGpu(callerCtx, w, h, q);
        }
        if (gpuApi.nvOFSetIOCudaStreams) {
            checkOf(gpuApi.nvOFSetIOCudaStreams(gpuHandle, stream, stream),
                    "Set GPU NVOF CUDA streams");
        }

        auto copyIn = [&](NvOFGPUBufferHandle dstBuf, CUdeviceptr srcPtr) {
            NV_OF_CUDA_BUFFER_STRIDE_INFO stride{};
            checkOf(gpuApi.nvOFGPUBufferGetStrideInfo(dstBuf, &stride),
                    "Query GPU NVOF input stride");
            CUDA_MEMCPY2D copy{};
            copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.srcDevice = srcPtr;
            copy.srcPitch = static_cast<size_t>(w) * 4;
            copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.dstDevice = gpuApi.nvOFGPUBufferGetCUdeviceptr(dstBuf);
            copy.dstPitch = stride.strideInfo[0].strideXInBytes;
            copy.WidthInBytes = static_cast<size_t>(w) * 4;
            copy.Height = static_cast<size_t>(h);
            checkCu(cuMemcpy2DAsync(&copy, stream), "Copy VRAM proxy into GPU NVOF");
        };
        copyIn(gpuInput, currRgba8);
        copyIn(gpuReference, prevRgba8);

        NV_OF_EXECUTE_INPUT_PARAMS in{};
        in.inputFrame = gpuInput;
        in.referenceFrame = gpuReference;
        in.disableTemporalHints = NV_OF_TRUE;
        NV_OF_EXECUTE_OUTPUT_PARAMS fwdOut{};
        fwdOut.outputBuffer = gpuOutput;
        if (gpuCostEnabled) fwdOut.outputCostBuffer = gpuCost;
        checkOf(gpuApi.nvOFExecute(gpuHandle, &in, &fwdOut), "Execute GPU NVOF forward");

        if (gpuBidirectional) {
            NV_OF_EXECUTE_INPUT_PARAMS bwdIn{};
            bwdIn.inputFrame = gpuReference;
            bwdIn.referenceFrame = gpuInput;
            bwdIn.disableTemporalHints = NV_OF_TRUE;
            NV_OF_EXECUTE_OUTPUT_PARAMS bwdOut{};
            bwdOut.outputBuffer = gpuBackwardOutput;
            if (gpuCostEnabled) bwdOut.outputCostBuffer = gpuBackwardCost;
            checkOf(gpuApi.nvOFExecute(gpuHandle, &bwdIn, &bwdOut), "Execute GPU NVOF backward");
        }

        const int sw = (w + gpuGrid - 1) / gpuGrid;
        const int sh = (h + gpuGrid - 1) / gpuGrid;
        auto copyOut = [&](NvOFGPUBufferHandle srcBuf, CUdeviceptr dstPtr, size_t elemBytes) {
            if (!dstPtr || !srcBuf) return;
            NV_OF_CUDA_BUFFER_STRIDE_INFO stride{};
            checkOf(gpuApi.nvOFGPUBufferGetStrideInfo(srcBuf, &stride),
                    "Query GPU NVOF output stride");
            CUDA_MEMCPY2D copy{};
            copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.srcDevice = gpuApi.nvOFGPUBufferGetCUdeviceptr(srcBuf);
            copy.srcPitch = stride.strideInfo[0].strideXInBytes;
            copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.dstDevice = dstPtr;
            copy.dstPitch = static_cast<size_t>(sw) * elemBytes;
            copy.WidthInBytes = static_cast<size_t>(sw) * elemBytes;
            copy.Height = static_cast<size_t>(sh);
            checkCu(cuMemcpy2DAsync(&copy, stream), "Copy GPU NVOF sparse output to shared VRAM");
        };

        copyOut(gpuOutput, static_cast<CUdeviceptr>(out.fwdSparsePtr), 4);
        if (gpuBidirectional) {
            copyOut(gpuBackwardOutput, static_cast<CUdeviceptr>(out.bwdSparsePtr), 4);
        }
        if (gpuCostEnabled) {
            copyOut(gpuCost, static_cast<CUdeviceptr>(out.fwdCostPtr), 1);
            if (gpuBidirectional) {
                copyOut(gpuBackwardCost, static_cast<CUdeviceptr>(out.bwdCostPtr), 1);
            }
        }

        if (gpuDoneEvent && cuEventRecord(gpuDoneEvent, stream) == CUDA_SUCCESS) {
            gpuDoneRecorded = true;
        }

        out.grid = gpuGrid;
        out.sparseWidth = sw;
        out.sparseHeight = sh;
        out.bidirectional = gpuBidirectional;
        out.costEnabled = gpuCostEnabled;
    }
    void destroy() noexcept {
        if (context && cuCtxPushCurrent(context) == CUDA_SUCCESS) {
            if (cpuStream) {
                cuStreamSynchronize(cpuStream);
            }
            for (auto buffer : {input, reference, output, backwardOutput, cost, backwardCost})
                if (buffer && api.nvOFDestroyGPUBufferCuda) api.nvOFDestroyGPUBufferCuda(buffer);
            if (handle && api.nvOFDestroy) api.nvOFDestroy(handle);
            if (cpuStream) {
                cuStreamDestroy(cpuStream);
                cpuStream = nullptr;
            }
            CUcontext previous = nullptr;
            cuCtxPopCurrent(&previous);
        }
        input = reference = output = backwardOutput = cost = backwardCost = nullptr;
        handle = nullptr;
        cpuStream = nullptr;
        bidirectional = false;
        costEnabled = false;
        if (context) {
            if (cpuUsesPrimaryCtx) {
                cuDevicePrimaryCtxRelease(cpuDevice);
            } else {
                cuCtxDestroy(context);
            }
        }
        context = nullptr;
        cpuUsesPrimaryCtx = false;
        cpuDevice = 0;
        api = {};
        if (module) FreeLibrary(module);
        module = nullptr;
        width = height = quality = 0;
        confidence.clear();
    }

    void initialize(int w, int h, int q) {
        destroy();
        try {
            checkCu(cuInit(0), "Initialize optical flow CUDA driver");
            cpuDevice = selectCudaDeviceByLuid(hasSharedAdapterLuid, sharedAdapterLuid);
            if (cuDevicePrimaryCtxRetain(&context, cpuDevice) == CUDA_SUCCESS && context) {
                cpuUsesPrimaryCtx = true;
            } else {
                cpuUsesPrimaryCtx = false;
                checkCu(cuCtxCreate(&context, CU_CTX_SCHED_BLOCKING_SYNC, cpuDevice),
                        "Create optical flow context");
                CUcontext popped = nullptr;
                checkCu(cuCtxPopCurrent(&popped), "Restore caller CUDA context");
            }
            ContextScope scope(context);
            checkCu(cuStreamCreate(&cpuStream, CU_STREAM_DEFAULT),
                    "Create optical flow CUDA stream");
            module = LoadLibraryExW(L"nvofapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!module)
                throw std::runtime_error("NVIDIA optical flow driver nvofapi64.dll unavailable");
            using Create = NV_OF_STATUS(NVOFAPI*)(uint32_t, NV_OF_CUDA_API_FUNCTION_LIST*);
            const auto create =
                reinterpret_cast<Create>(GetProcAddress(module, "NvOFAPICreateInstanceCuda"));
            if (!create) throw std::runtime_error("NVOF CUDA API unavailable");
            checkOf(create(NV_OF_API_VERSION, &api), "Load NVOF CUDA API");
            checkOf(api.nvCreateOpticalFlowCuda(context, &handle), "Create NVOF");
            uint32_t count = 0;
            checkOf(
                api.nvOFGetCaps(handle, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES, nullptr, &count),
                "Query NVOF grid count");
            std::vector<uint32_t> supported(count);
            checkOf(api.nvOFGetCaps(handle, NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES,
                                    supported.data(), &count),
                    "Query NVOF grids");
            grid = q >= 4 ? 2 : 4;
            if (std::find(supported.begin(), supported.end(), static_cast<uint32_t>(grid)) ==
                supported.end())
                throw std::runtime_error(
                    "Selected NVOF quality grid unsupported; select another quality explicitly");

            auto tryInit = [&](bool tryCost) -> bool {
                NV_OF_INIT_PARAMS init{};
                init.width = static_cast<uint32_t>(w);
                init.height = static_cast<uint32_t>(h);
                init.outGridSize = static_cast<NV_OF_OUTPUT_VECTOR_GRID_SIZE>(grid);
                init.mode = NV_OF_MODE_OPTICALFLOW;
                init.perfLevel = q == 1
                                     ? NV_OF_PERF_LEVEL_FAST
                                     : (q == 2 || q == 4 ? NV_OF_PERF_LEVEL_MEDIUM
                                                         : NV_OF_PERF_LEVEL_SLOW);
                init.enableOutputCost = tryCost ? NV_OF_TRUE : NV_OF_FALSE;
                return api.nvOFInit(handle, &init) == NV_OF_SUCCESS;
            };

            // Fast (q==1): single forward pass + cost; Balanced+ (q>=2): bidirectional + cost
            // (matches GPU NVOF in initializeGpu).
            bidirectional = (q >= 2);
            if (tryInit(true)) {
                costEnabled = true;
            } else {
                NV_OF_INIT_PARAMS init{};
                init.width = static_cast<uint32_t>(w);
                init.height = static_cast<uint32_t>(h);
                init.outGridSize = static_cast<NV_OF_OUTPUT_VECTOR_GRID_SIZE>(grid);
                init.mode = NV_OF_MODE_OPTICALFLOW;
                init.perfLevel = q == 1
                                     ? NV_OF_PERF_LEVEL_FAST
                                     : (q == 2 || q == 4 ? NV_OF_PERF_LEVEL_MEDIUM
                                                         : NV_OF_PERF_LEVEL_SLOW);
                checkOf(api.nvOFInit(handle, &init), "Initialize NVOF profile");
                costEnabled = false;
            }

            if (api.nvOFSetIOCudaStreams && cpuStream) {
                checkOf(api.nvOFSetIOCudaStreams(handle, cpuStream, cpuStream),
                        "Set NVOF CUDA stream");
            }

            NV_OF_BUFFER_DESCRIPTOR desc{};
            desc.width = static_cast<uint32_t>(w);
            desc.height = static_cast<uint32_t>(h);
            desc.bufferFormat = NV_OF_BUFFER_FORMAT_ABGR8;
            desc.bufferUsage = NV_OF_BUFFER_USAGE_INPUT;
            checkOf(api.nvOFCreateGPUBufferCuda(handle, &desc, NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR,
                                                &input),
                    "Allocate NVOF input");
            checkOf(api.nvOFCreateGPUBufferCuda(handle, &desc, NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR,
                                                &reference),
                    "Allocate NVOF reference");

            const uint32_t sw = static_cast<uint32_t>((w + grid - 1) / grid);
            const uint32_t sh = static_cast<uint32_t>((h + grid - 1) / grid);
            desc.width = sw;
            desc.height = sh;
            desc.bufferFormat = NV_OF_BUFFER_FORMAT_SHORT2;
            desc.bufferUsage = NV_OF_BUFFER_USAGE_OUTPUT;
            checkOf(api.nvOFCreateGPUBufferCuda(handle, &desc, NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR,
                                                &output),
                    "Allocate NVOF output");
            if (bidirectional) {
                checkOf(api.nvOFCreateGPUBufferCuda(handle, &desc,
                                                    NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR,
                                                    &backwardOutput),
                        "Allocate NVOF backward output");
            }
            if (costEnabled) {
                desc.bufferFormat = NV_OF_BUFFER_FORMAT_UINT8;
                desc.bufferUsage = NV_OF_BUFFER_USAGE_COST;
                checkOf(api.nvOFCreateGPUBufferCuda(handle, &desc,
                                                    NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR, &cost),
                        "Allocate NVOF cost");
                if (bidirectional) {
                    checkOf(api.nvOFCreateGPUBufferCuda(handle, &desc,
                                                        NV_OF_CUDA_BUFFER_TYPE_CUDEVICEPTR,
                                                        &backwardCost),
                            "Allocate NVOF backward cost");
                }
            }
            width = w;
            height = h;
            quality = q;
        } catch (...) {
            destroy();
            throw;
        }
    }

    MotionField nvidia(const std::vector<unsigned char>& current,
                       const std::vector<unsigned char>& previous, int w, int h, int q) {
        if (!handle || width != w || height != h || quality != q) initialize(w, h, q);
        ContextScope scope(context);
        auto upload = [&](NvOFGPUBufferHandle buffer, const std::vector<unsigned char>& pixels) {
            NV_OF_CUDA_BUFFER_STRIDE_INFO stride{};
            checkOf(api.nvOFGPUBufferGetStrideInfo(buffer, &stride), "Query NVOF input stride");
            CUDA_MEMCPY2D copy{};
            copy.srcMemoryType = CU_MEMORYTYPE_HOST;
            copy.srcHost = pixels.data();
            copy.srcPitch = static_cast<size_t>(w) * 4;
            copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.dstDevice = api.nvOFGPUBufferGetCUdeviceptr(buffer);
            copy.dstPitch = stride.strideInfo[0].strideXInBytes;
            copy.WidthInBytes = static_cast<size_t>(w) * 4;
            copy.Height = static_cast<size_t>(h);
            if (api.nvOFSetIOCudaStreams && cpuStream) {
                checkCu(cuMemcpy2DAsync(&copy, cpuStream), "Upload NVOF frame");
            } else {
                checkCu(cuMemcpy2D(&copy), "Upload NVOF frame");
            }
        };
        upload(input, current);
        upload(reference, previous);

        NV_OF_EXECUTE_INPUT_PARAMS in{};
        in.inputFrame = input;
        in.referenceFrame = reference;
        in.disableTemporalHints = NV_OF_TRUE;
        NV_OF_EXECUTE_OUTPUT_PARAMS out{};
        out.outputBuffer = output;
        if (costEnabled) out.outputCostBuffer = cost;
        checkOf(api.nvOFExecute(handle, &in, &out), "Estimate NVOF forward");

        if (bidirectional) {
            NV_OF_EXECUTE_INPUT_PARAMS bwdIn{};
            bwdIn.inputFrame = reference;
            bwdIn.referenceFrame = input;
            bwdIn.disableTemporalHints = NV_OF_TRUE;
            NV_OF_EXECUTE_OUTPUT_PARAMS bwdOut{};
            bwdOut.outputBuffer = backwardOutput;
            if (costEnabled) bwdOut.outputCostBuffer = backwardCost;
            checkOf(api.nvOFExecute(handle, &bwdIn, &bwdOut), "Estimate NVOF backward");
        }
        if (api.nvOFSetIOCudaStreams && cpuStream) {
            checkCu(cuStreamSynchronize(cpuStream), "Synchronize NVOF stream");
        } else {
            checkCu(cuCtxSynchronize(), "Synchronize NVOF output");
        }

        const int sw = (w + grid - 1) / grid;
        const int sh = (h + grid - 1) / grid;
        auto readShort2 = [&](NvOFGPUBufferHandle buf) {
            std::vector<int16_t> sparse(static_cast<std::size_t>(sw) * sh * 2);
            NV_OF_CUDA_BUFFER_STRIDE_INFO stride{};
            checkOf(api.nvOFGPUBufferGetStrideInfo(buf, &stride), "Query NVOF output stride");
            CUDA_MEMCPY2D copy{};
            copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.srcDevice = api.nvOFGPUBufferGetCUdeviceptr(buf);
            copy.srcPitch = stride.strideInfo[0].strideXInBytes;
            copy.dstMemoryType = CU_MEMORYTYPE_HOST;
            copy.dstHost = sparse.data();
            copy.dstPitch = static_cast<size_t>(sw) * 4;
            copy.WidthInBytes = static_cast<size_t>(sw) * 4;
            copy.Height = static_cast<size_t>(sh);
            checkCu(cuMemcpy2D(&copy), "Read NVOF vectors");
            return sparse;
        };
        auto readCost = [&](NvOFGPUBufferHandle buf) {
            std::vector<uint8_t> sparse(static_cast<std::size_t>(sw) * sh);
            NV_OF_CUDA_BUFFER_STRIDE_INFO stride{};
            checkOf(api.nvOFGPUBufferGetStrideInfo(buf, &stride), "Query NVOF cost stride");
            CUDA_MEMCPY2D copy{};
            copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
            copy.srcDevice = api.nvOFGPUBufferGetCUdeviceptr(buf);
            copy.srcPitch = stride.strideInfo[0].strideXInBytes;
            copy.dstMemoryType = CU_MEMORYTYPE_HOST;
            copy.dstHost = sparse.data();
            copy.dstPitch = static_cast<size_t>(sw);
            copy.WidthInBytes = static_cast<size_t>(sw);
            copy.Height = static_cast<size_t>(sh);
            checkCu(cuMemcpy2D(&copy), "Read NVOF cost");
            return sparse;
        };

        const auto fwdSparse = readShort2(output);
        const auto bwdSparse = bidirectional ? readShort2(backwardOutput) : std::vector<int16_t>{};
        const auto fwdCost = costEnabled ? readCost(cost) : std::vector<uint8_t>{};
        const auto bwdCost = (bidirectional && costEnabled) ? readCost(backwardCost)
                                                            : std::vector<uint8_t>{};

        // Magpie 0.6.14 dense flow + bidirectional consistency + cost confidence
        MotionField dense(static_cast<std::size_t>(w) * h * 2);
        confidence.resize(static_cast<std::size_t>(w) * h);

        auto sampleFlow = [&](const std::vector<int16_t>& field, float srcX, float srcY,
                              float& vx, float& vy) noexcept {
            const float gx = srcX / static_cast<float>(grid) - 0.5f;
            const float gy = srcY / static_cast<float>(grid) - 0.5f;
            const int ix = static_cast<int>(std::floor(gx));
            const int iy = static_cast<int>(std::floor(gy));
            const float fx = gx - ix;
            const float fy = gy - iy;
            auto load = [&](int x, int y, int c) noexcept {
                const int cx = std::clamp(x, 0, sw - 1);
                const int cy = std::clamp(y, 0, sh - 1);
                return static_cast<float>(field[(static_cast<std::size_t>(cy) * sw + cx) * 2 + c]) /
                       32.0f;
            };
            vx = std::lerp(std::lerp(load(ix, iy, 0), load(ix + 1, iy, 0), fx),
                           std::lerp(load(ix, iy + 1, 0), load(ix + 1, iy + 1, 0), fx), fy);
            vy = std::lerp(std::lerp(load(ix, iy, 1), load(ix + 1, iy, 1), fx),
                           std::lerp(load(ix, iy + 1, 1), load(ix + 1, iy + 1, 1), fx), fy);
        };
        auto sampleCostVal = [&](const std::vector<uint8_t>& field, float srcX,
                                 float srcY) noexcept {
            const float gx = srcX / static_cast<float>(grid) - 0.5f;
            const float gy = srcY / static_cast<float>(grid) - 0.5f;
            const int ix = static_cast<int>(std::floor(gx));
            const int iy = static_cast<int>(std::floor(gy));
            const float fx = gx - ix;
            const float fy = gy - iy;
            auto load = [&](int x, int y) noexcept {
                const int cx = std::clamp(x, 0, sw - 1);
                const int cy = std::clamp(y, 0, sh - 1);
                return static_cast<float>(field[static_cast<std::size_t>(cy) * sw + cx]) / 255.0f;
            };
            return std::lerp(std::lerp(load(ix, iy), load(ix + 1, iy), fx),
                             std::lerp(load(ix, iy + 1), load(ix + 1, iy + 1), fx), fy);
        };

        parallelRows(h, static_cast<std::size_t>(w) * h, [&](int y) noexcept {
            const float py = static_cast<float>(y) + 0.5f;
            for (int x = 0; x < w; ++x) {
                const float px = static_cast<float>(x) + 0.5f;
                float fx = 0.0f, fy = 0.0f;
                sampleFlow(fwdSparse, px, py, fx, fy);
                float conf = costEnabled ? (1.0f - sampleCostVal(fwdCost, px, py)) : 0.65f;
                if (bidirectional) {
                    const float rx = px + fx;
                    const float ry = py + fy;
                    const bool inside = rx >= 0.0f && ry >= 0.0f && rx < static_cast<float>(w) &&
                                        ry < static_cast<float>(h);
                    if (inside) {
                        float bx = 0.0f, by = 0.0f;
                        sampleFlow(bwdSparse, rx, ry, bx, by);
                        const float fbErr = std::hypot(fx + bx, fy + by);
                        const float threshold = 0.75f + 0.05f * std::hypot(fx, fy);
                        conf *= std::clamp(1.0f - fbErr / threshold, 0.0f, 1.0f);
                        if (costEnabled) {
                            conf *= (1.0f - sampleCostVal(bwdCost, rx, ry));
                        }
                    } else {
                        conf = 0.0f;
                    }
                }
                conf = std::clamp(conf, 0.0f, 1.0f);
                const std::size_t idx = static_cast<std::size_t>(y) * w + x;
                confidence[idx] = conf;
                // Attenuate unreliable/occluded vectors smoothly so garbage MVs
                // do not corrupt NR or Flow+ history.
                const float trust = conf < 0.05f ? 0.0f : (conf < 0.15f ? (conf - 0.05f) * 10.0f : 1.0f);
                dense[idx * 2 + 0] = fx * trust;
                dense[idx * 2 + 1] = fy * trust;
            }
        });
        return dense;
    }
};

OpticalFlow::OpticalFlow() : impl_(std::make_unique<Impl>()) {}
OpticalFlow::~OpticalFlow() = default;
void OpticalFlow::setSharedDevice(ID3D12Device* device) {
    impl_->hasSharedAdapterLuid = (device != nullptr);
    impl_->sharedAdapterLuid = device ? device->GetAdapterLuid() : LUID{};
    impl_->amd.setSharedDevice(device);
    impl_->laminar.setSharedDevice(device, impl_->sharedAdapterLuid);
}
const std::vector<float>& OpticalFlow::lastConfidence() const noexcept { return impl_->confidence; }
void OpticalFlow::reset() {
    impl_->destroy();
    impl_->destroyGpu();
    impl_->amd.reset();
    impl_->laminar.reset();
    impl_->cachedProxy.clear();
    impl_->cachedProxyHash = 0;
    impl_->cachedProxyW = impl_->cachedProxyH = 0;
    impl_->lastCpuMethod = FlowMethod::None;
    impl_->lastLaminarQuality = -1;
}
void OpticalFlow::estimateGpuSparse(CUctx_st* callerContext, CUstream_st* stream,
                                    std::uint64_t currRgba8Ptr, std::uint64_t prevRgba8Ptr,
                                    int width, int height, int quality, NvofSparseGpuOutput& out) {
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384) {
        throw std::invalid_argument("Invalid GPU NVOF image extent");
    }
    if (quality < 1 || quality > 5) {
        throw std::invalid_argument("Invalid GPU NVOF quality");
    }
    impl_->executeGpuSparse(reinterpret_cast<CUcontext>(callerContext),
                            reinterpret_cast<CUstream>(stream),
                            static_cast<CUdeviceptr>(currRgba8Ptr),
                            static_cast<CUdeviceptr>(prevRgba8Ptr), width, height, quality, out);
}
MotionField OpticalFlow::estimate(std::span<const float> current, std::span<const float> previous,
                                  int w, int h, const Feature18Settings& codec,
                                  const FlowSettings& s) {
    if (s.external)
        throw std::invalid_argument("External mode must supply a validated motion field");
    if (s.method == FlowMethod::None) {
        impl_->confidence.clear();
        impl_->lastCpuMethod = FlowMethod::None;
        return {};
    }
    if ((s.method == FlowMethod::Nvidia && (s.nvidiaQuality < 1 || s.nvidiaQuality > 5)) ||
        (s.method == FlowMethod::Amd && (s.amdQuality < 0 || s.amdQuality > 1)) ||
        ((s.method == FlowMethod::LaminarDis || s.method == FlowMethod::LaminarCpmLk) &&
         (s.laminarQuality < 0 || s.laminarQuality > 2)))
        throw std::invalid_argument("Invalid optical flow quality");

    auto quickSampleHash = [&](std::span<const float> frame) noexcept -> std::uint64_t {
        std::uint64_t hash = 14695981039346656037ULL;
        const std::size_t n = frame.size();
        const std::size_t step = std::max<std::size_t>(1, n / 4096);
        for (std::size_t i = 0; i < n; i += step) {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &frame[i], sizeof(bits));
            hash ^= bits;
            hash *= 1099511628211ULL;
        }
        hash ^= static_cast<std::uint64_t>(codec.inputEncoding) * 2654435761ULL;
        hash ^= codec.premultiplied ? 0x9e3779b97f4a7c15ULL : 0ULL;
        auto mixFloat = [&](float v) noexcept {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &v, sizeof(bits));
            hash ^= bits;
            hash *= 1099511628211ULL;
        };
        mixFloat(codec.paperWhiteScale);
        mixFloat(codec.referenceWhiteNits);
        mixFloat(codec.peakNits);
        mixFloat(codec.hdrTransferStrength);
        return hash;
    };

    const std::uint64_t prevHash = quickSampleHash(previous);
    const bool reusedPrevProxy = !impl_->cachedProxy.empty() && impl_->cachedProxyW == w &&
                                 impl_->cachedProxyH == h && impl_->cachedProxyHash == prevHash;
    std::vector<unsigned char> b;
    if (reusedPrevProxy) {
        b = std::move(impl_->cachedProxy);
    } else {
        b = makeFlowProxy(previous, w, h, codec);
    }
    const auto a = makeFlowProxy(current, w, h, codec);
    impl_->cachedProxy = a;
    impl_->cachedProxyHash = quickSampleHash(current);
    impl_->cachedProxyW = w;
    impl_->cachedProxyH = h;

    if (s.method == FlowMethod::Nvidia) {
        try {
            auto result = impl_->nvidia(a, b, w, h, s.nvidiaQuality);
            impl_->lastCpuMethod = FlowMethod::Nvidia;
            impl_->lastLaminarQuality = -1;
            return result;
        } catch (...) {
            impl_->lastCpuMethod = FlowMethod::None;
            impl_->lastLaminarQuality = -1;
            throw;
        }
    }
    if (s.method == FlowMethod::Amd) {
        impl_->confidence.clear();
        try {
            auto result = impl_->amd.estimate(a, b, w, h, s.amdQuality);
            impl_->lastCpuMethod = FlowMethod::Amd;
            impl_->lastLaminarQuality = -1;
            return result;
        } catch (...) {
            impl_->lastCpuMethod = FlowMethod::None;
            impl_->lastLaminarQuality = -1;
            throw;
        }
    }
    if (s.method == FlowMethod::LaminarDis || s.method == FlowMethod::LaminarCpmLk) {
        impl_->confidence.clear();
        const bool reuseLaminarPrev = reusedPrevProxy && impl_->lastCpuMethod == s.method &&
                                      impl_->lastLaminarQuality == s.laminarQuality;
        const bool useCpmLk = (s.method == FlowMethod::LaminarCpmLk);
        try {
            auto result = impl_->laminar.estimate(a.data(), b.data(), w, h, useCpmLk,
                                                  s.laminarQuality, reuseLaminarPrev);
            impl_->lastCpuMethod = s.method;
            impl_->lastLaminarQuality = s.laminarQuality;
            return result;
        } catch (...) {
            impl_->lastCpuMethod = FlowMethod::None;
            impl_->lastLaminarQuality = -1;
            throw;
        }
    }
    throw std::invalid_argument("Unknown optical flow method");
}

void drainDeferredOpticalFlowCleanupsOnUnload() noexcept {
    std::vector<DeferredNvofCleanup> pending;
    {
        std::scoped_lock lock(deferredNvofMutex());
        pending.swap(deferredNvofQueue());
    }
    for (auto& item : pending) {
        if (item.ctx && cuCtxPushCurrent(item.ctx) == CUDA_SUCCESS) {
            destroyNvofInCurrentContext(item);
            CUcontext prev = nullptr;
            cuCtxPopCurrent(&prev);
        } else if (item.module) {
            // Owning CUDA context is already destroyed; driver freed GPU buffers.
            FreeLibrary(item.module);
            item.module = nullptr;
        }
    }
}
}  // namespace resolve_dlss5
