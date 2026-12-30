// SPDX-License-Identifier: GPL-3.0-only
#include "CudaD3D12Bridge.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <vector>

#include "OpticalFlow.h"

namespace resolve_dlss5 {
namespace {
using Microsoft::WRL::ComPtr;

constexpr DWORD kCudaEventTimeoutMs = 10000;

bool waitEventBounded(CUevent ev, ID3D12Device* dev, DWORD timeoutMs = kCudaEventTimeoutMs) noexcept {
    if (!ev) return true;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    int spins = 0;
    for (;;) {
        const CUresult q = cuEventQuery(ev);
        if (q == CUDA_SUCCESS) return true;
        if (q != CUDA_ERROR_NOT_READY) return false;
        if (dev && FAILED(dev->GetDeviceRemovedReason())) return false;
        if (GetTickCount64() >= deadline) return false;
        if (spins < 16) {
            ++spins;
            Sleep(0);
        } else {
            Sleep(1);
        }
    }
}

bool resourceMatchesDevice(ID3D12DeviceChild* child, ID3D12Device* expected) noexcept {
    if (!child || !expected) return true;
    ComPtr<ID3D12Device> owner;
    if (FAILED(child->GetDevice(IID_PPV_ARGS(&owner)))) return false;
    return owner.Get() == expected;
}

// Process-wide deferred cleanup list for CUDA external memory/semaphore/event handles
// (plus their backing D3D12 COM refs & Win32 shared handles) released on non-CUDA UI
// threads (e.g. Resolve's OFX destroyInstance thread). Drained on the owning CUcontext
// whenever any render-thread bridge runs in that context or on plugin unload, preserving
// waitEventBounded -> cuMemFree -> cuDestroyExternalMemory/Semaphore -> D3D12 Release order.
struct DeferredCudaCleanup {
    CUcontext ctx = nullptr;
    ComPtr<ID3D12Device> d3dDevice;
    CUevent copyDoneEvent = nullptr;
    bool copyDoneRecorded = false;
    CUevent refCopyEvent = nullptr;
    std::vector<CUdeviceptr> devicePtrs;
    std::vector<CUexternalMemory> externalMemories;
    std::vector<CUexternalSemaphore> externalSemaphores;
    std::vector<ComPtr<ID3D12Resource>> d3dResources;
    ComPtr<ID3D12Fence> d3dFence;
    std::vector<HANDLE> winHandles;

    DeferredCudaCleanup() = default;
    DeferredCudaCleanup(const DeferredCudaCleanup&) = delete;
    DeferredCudaCleanup& operator=(const DeferredCudaCleanup&) = delete;
    DeferredCudaCleanup(DeferredCudaCleanup&& other) noexcept
        : ctx(other.ctx),
          d3dDevice(std::move(other.d3dDevice)),
          copyDoneEvent(other.copyDoneEvent),
          copyDoneRecorded(other.copyDoneRecorded),
          refCopyEvent(other.refCopyEvent),
          devicePtrs(std::move(other.devicePtrs)),
          externalMemories(std::move(other.externalMemories)),
          externalSemaphores(std::move(other.externalSemaphores)),
          d3dResources(std::move(other.d3dResources)),
          d3dFence(std::move(other.d3dFence)),
          winHandles(std::move(other.winHandles)) {
        other.ctx = nullptr;
        other.copyDoneEvent = nullptr;
        other.copyDoneRecorded = false;
        other.refCopyEvent = nullptr;
        other.winHandles.clear();
    }
    DeferredCudaCleanup& operator=(DeferredCudaCleanup&& other) noexcept {
        if (this != &other) {
            closeWinHandlesAndD3D();
            ctx = other.ctx;
            d3dDevice = std::move(other.d3dDevice);
            copyDoneEvent = other.copyDoneEvent;
            copyDoneRecorded = other.copyDoneRecorded;
            refCopyEvent = other.refCopyEvent;
            devicePtrs = std::move(other.devicePtrs);
            externalMemories = std::move(other.externalMemories);
            externalSemaphores = std::move(other.externalSemaphores);
            d3dResources = std::move(other.d3dResources);
            d3dFence = std::move(other.d3dFence);
            winHandles = std::move(other.winHandles);
            other.ctx = nullptr;
            other.copyDoneEvent = nullptr;
            other.copyDoneRecorded = false;
            other.refCopyEvent = nullptr;
            other.winHandles.clear();
        }
        return *this;
    }
    ~DeferredCudaCleanup() {
        closeWinHandlesAndD3D();
    }

    void closeWinHandlesAndD3D() noexcept {
        for (HANDLE h : winHandles) {
            if (h) CloseHandle(h);
        }
        winHandles.clear();
        d3dFence.Reset();
        d3dResources.clear();
        d3dDevice.Reset();
    }

    [[nodiscard]] bool empty() const noexcept {
        return !copyDoneEvent && !refCopyEvent && devicePtrs.empty() && externalMemories.empty() &&
               externalSemaphores.empty() && d3dResources.empty() && !d3dFence &&
               winHandles.empty();
    }
};

// Heap-allocated immortal containers avoid releasing D3D12 COM objects inside DllMain
// static destructors under the Windows OS loader lock. Explicitly drained on plugin unload.
std::mutex& deferredCudaMutex() noexcept {
    static auto* m = new std::mutex();
    return *m;
}

std::vector<DeferredCudaCleanup>& deferredCudaCleanups() noexcept {
    static auto* q = new std::vector<DeferredCudaCleanup>();
    return *q;
}

void destroyDeferredEntryInActiveContext(DeferredCudaCleanup& item,
                                         DWORD timeoutMs = kCudaEventTimeoutMs) noexcept {
    if (item.copyDoneEvent) {
        if (item.copyDoneRecorded) {
            waitEventBounded(item.copyDoneEvent, item.d3dDevice.Get(), timeoutMs);
        }
        cuEventDestroy(item.copyDoneEvent);
        item.copyDoneEvent = nullptr;
    }
    if (item.refCopyEvent) {
        cuEventDestroy(item.refCopyEvent);
        item.refCopyEvent = nullptr;
    }
    for (CUdeviceptr ptr : item.devicePtrs) {
        if (ptr) cuMemFree(ptr);
    }
    for (CUexternalMemory mem : item.externalMemories) {
        if (mem) cuDestroyExternalMemory(mem);
    }
    for (CUexternalSemaphore sem : item.externalSemaphores) {
        if (sem) cuDestroyExternalSemaphore(sem);
    }
    item.devicePtrs.clear();
    item.externalMemories.clear();
    item.externalSemaphores.clear();
    item.closeWinHandlesAndD3D();
}

void enqueueDeferredCudaCleanup(DeferredCudaCleanup&& entry) noexcept {
    if (!entry.ctx || entry.empty()) return;
    try {
        std::scoped_lock lock(deferredCudaMutex());
        deferredCudaCleanups().push_back(std::move(entry));
    } catch (...) {
        // Cannot throw from noexcept teardown paths; entry destructor cleans up Win32/D3D12 refs.
    }
}

void drainDeferredCudaCleanups(CUcontext currentCtx) noexcept {
    if (!currentCtx) return;
    std::vector<DeferredCudaCleanup> ready;
    {
        std::scoped_lock lock(deferredCudaMutex());
        auto& q = deferredCudaCleanups();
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
        destroyDeferredEntryInActiveContext(item);
    }
}

struct RefCopySyncGuard {
    CUevent event = nullptr;
    ID3D12Device* device = nullptr;
    bool active = false;
    ~RefCopySyncGuard() {
        if (active && event) {
            waitEventBounded(event, device, kCudaEventTimeoutMs);
        }
    }
};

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

    void release(bool sameCtx, DeferredCudaCleanup* deferred = nullptr) noexcept {
        if (sameCtx) {
            if (cuPtr) cuMemFree(cuPtr);
            if (cuMem) cuDestroyExternalMemory(cuMem);
            cuMem = nullptr;
            cuPtr = 0;
            if (handle) {
                CloseHandle(handle);
                handle = nullptr;
            }
            d3d.Reset();
        } else if (deferred) {
            try {
                if (cuPtr) deferred->devicePtrs.push_back(cuPtr);
                if (cuMem) deferred->externalMemories.push_back(cuMem);
                if (d3d) deferred->d3dResources.push_back(std::move(d3d));
                if (handle) deferred->winHandles.push_back(handle);
            } catch (...) {
                if (handle) CloseHandle(handle);
                d3d.Reset();
            }
            cuMem = nullptr;
            cuPtr = 0;
            handle = nullptr;
            d3d.Reset();
        } else {
            cuMem = nullptr;
            cuPtr = 0;
            if (handle) {
                CloseHandle(handle);
                handle = nullptr;
            }
            d3d.Reset();
        }
        bytes = 0;
    }
};
}  // namespace

struct CudaD3D12Bridge::Impl {
    mutable std::mutex mutex;
    mutable std::mutex errorMutex;  // Leaf lock for UI-safe lastError() reads
    std::string lastError;
    ComPtr<ID3D12Device> boundDevice;
    CUcontext boundContext = nullptr;
    int width = 0;
    int height = 0;
    bool active = false;
    std::atomic<bool> activeAtomic{false};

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
    CUevent copyDoneEvent = nullptr;
    bool copyDoneRecorded = false;
    CUstream lastStream = nullptr;
    std::uint64_t streamSwitchCount = 0;
    CUevent refCopyEvent = nullptr;
    std::uint64_t fenceValue = 0;

    ~Impl() { release(); }

    bool fail(const std::string& msg) {
        {
            std::scoped_lock lock(errorMutex);
            lastError = msg;
        }
        writeDiagnosticLog("CudaD3D12Bridge: " + msg);
        return false;
    }

    void clearError() noexcept {
        std::scoped_lock lock(errorMutex);
        lastError.clear();
    }

    std::string getLastError() const {
        std::scoped_lock lock(errorMutex);
        return lastError;
    }

    bool verifyResourceDevices(ID3D12Device* expected) const noexcept {
        return resourceMatchesDevice(input.d3d.Get(), expected) &&
               resourceMatchesDevice(output.d3d.Get(), expected) &&
               resourceMatchesDevice(refInput.d3d.Get(), expected) &&
               resourceMatchesDevice(d3dFence.Get(), expected);
    }

    bool waitPreviousCopyDone(CUstream stream) {
        if (copyDoneEvent && copyDoneRecorded) {
            if (lastStream != stream) {
                if (lastStream != nullptr && streamSwitchCount < 16) {
                    char buf[160]{};
                    std::snprintf(
                        buf, sizeof(buf),
                        "CudaD3D12Bridge: CUDA stream switch 0x%llx -> 0x%llx (serializing via "
                        "copyDoneEvent)",
                        static_cast<unsigned long long>(
                            reinterpret_cast<std::uintptr_t>(lastStream)),
                        static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(stream)));
                    writeDiagnosticLog(buf);
                }
                ++streamSwitchCount;
            }
            if (cuStreamWaitEvent(stream, copyDoneEvent, 0) != CUDA_SUCCESS) {
                return fail("cuStreamWaitEvent (copyDoneEvent) failed");
            }
        }
        return true;
    }

    void recordCopyDone(CUstream stream) noexcept {
        lastStream = stream;
        if (copyDoneEvent && cuEventRecord(copyDoneEvent, stream) == CUDA_SUCCESS) {
            copyDoneRecorded = true;
        }
    }

    void invalidatePrevProxy() noexcept { prevProxyValid = false; }

    void releaseNvofBuffers(bool sameCtx, DeferredCudaCleanup* deferred = nullptr) noexcept {
        proxyRgba8[0].release(sameCtx, deferred);
        proxyRgba8[1].release(sameCtx, deferred);
        fwdSparse.release(sameCtx, deferred);
        bwdSparse.release(sameCtx, deferred);
        fwdCost.release(sameCtx, deferred);
        bwdCost.release(sameCtx, deferred);
        nvofTW = 0;
        nvofTH = 0;
        currProxyIdx = 0;
        invalidatePrevProxy();
    }

    void release() noexcept {
        // Resolve destroys OFX instances on non-CUDA UI threads or after CUDA
        // context teardown. Destroy directly on the owning CUDA context; otherwise
        // defer CUDA handle destruction to g_deferredCudaCleanups so VRAM is
        // reclaimed on the next render-thread call in boundContext.
        CUcontext currentCtx = nullptr;
        const bool hasCurrentCtx =
            (cuCtxGetCurrent(&currentCtx) == CUDA_SUCCESS) && (currentCtx != nullptr);
        const bool sameCtx = (boundContext != nullptr) && hasCurrentCtx &&
                             (currentCtx == boundContext);

        if (sameCtx) {
            if (copyDoneEvent) {
                if (copyDoneRecorded) {
                    waitEventBounded(copyDoneEvent, boundDevice.Get(), kCudaEventTimeoutMs);
                }
                cuEventDestroy(copyDoneEvent);
            }
            if (refCopyEvent) {
                cuEventDestroy(refCopyEvent);
            }
            if (cuSem) {
                cuDestroyExternalSemaphore(cuSem);
            }
            releaseNvofBuffers(true, nullptr);
            refInput.release(true, nullptr);
            output.release(true, nullptr);
            input.release(true, nullptr);
        } else if (boundContext != nullptr) {
            DeferredCudaCleanup deferred;
            deferred.ctx = boundContext;
            deferred.d3dDevice = boundDevice;
            deferred.copyDoneEvent = copyDoneEvent;
            deferred.copyDoneRecorded = copyDoneRecorded;
            deferred.refCopyEvent = refCopyEvent;
            if (cuSem) {
                try {
                    deferred.externalSemaphores.push_back(cuSem);
                } catch (...) {
                }
            }
            deferred.d3dFence = std::move(d3dFence);
            if (fenceHandle) {
                try {
                    deferred.winHandles.push_back(fenceHandle);
                    fenceHandle = nullptr;
                } catch (...) {
                    CloseHandle(fenceHandle);
                    fenceHandle = nullptr;
                }
            }
            releaseNvofBuffers(false, &deferred);
            refInput.release(false, &deferred);
            output.release(false, &deferred);
            input.release(false, &deferred);
            enqueueDeferredCudaCleanup(std::move(deferred));
        } else {
            releaseNvofBuffers(false, nullptr);
            refInput.release(false, nullptr);
            output.release(false, nullptr);
            input.release(false, nullptr);
        }

        copyDoneEvent = nullptr;
        copyDoneRecorded = false;
        lastStream = nullptr;
        streamSwitchCount = 0;
        refCopyEvent = nullptr;
        cuSem = nullptr;
        if (fenceHandle) {
            CloseHandle(fenceHandle);
            fenceHandle = nullptr;
        }
        d3dFence.Reset();

        boundDevice.Reset();
        boundContext = nullptr;
        width = 0;
        height = 0;
        fenceValue = 0;
        active = false;
        activeAtomic.store(false, std::memory_order_release);

        if (hasCurrentCtx) {
            drainDeferredCudaCleanups(currentCtx);
        }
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
        drainDeferredCudaCleanups(currentCtx);
        if (active && boundDevice.Get() == device && boundContext == currentCtx && width == w &&
            height == h && boundDevice && SUCCEEDED(boundDevice->GetDeviceRemovedReason()) &&
            verifyResourceDevices(device)) {
            return true;
        }
        release();
        if (!device) return fail("D3D12 device not initialized");
        if (FAILED(device->GetDeviceRemovedReason())) {
            return fail("D3D12 device already removed");
        }
        if (!verifyLuid(luid)) return false;

        // Bind context + device before allocating CUDA imports so partial-init release() cleans up.
        boundContext = currentCtx;
        boundDevice = device;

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

        if (cuEventCreate(&copyDoneEvent, CU_EVENT_DISABLE_TIMING) != CUDA_SUCCESS ||
            cuEventCreate(&refCopyEvent, CU_EVENT_DISABLE_TIMING) != CUDA_SUCCESS) {
            release();
            return fail("cuEventCreate failed");
        }
        copyDoneRecorded = false;

        boundDevice = device;
        width = w;
        height = h;
        fenceValue = 0;
        active = true;
        activeAtomic.store(true, std::memory_order_release);
        writeDiagnosticLog("CudaD3D12Bridge initialized (" + std::to_string(w) + "x" +
                           std::to_string(h) + ")");
        return true;
    }

    bool ensureRefBuffer() {
        if (refInput.d3d) return true;
        const UINT64 bytes = static_cast<UINT64>(width) * height * 16ULL;
        if (!refInput.create(boundDevice.Get(), bytes, D3D12_RESOURCE_STATE_COMMON)) {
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
        if (copyDoneEvent && copyDoneRecorded) {
            waitEventBounded(copyDoneEvent, boundDevice.Get(), kCudaEventTimeoutMs);
            copyDoneRecorded = false;
        }
        releaseNvofBuffers(true);
        const UINT64 proxyBytes = static_cast<UINT64>(tw) * th * 4ULL;
        const UINT64 maxSw = static_cast<UINT64>((tw + 1) / 2);
        const UINT64 maxSh = static_cast<UINT64>((th + 1) / 2);
        const UINT64 sparseBytes = std::max<UINT64>(64ULL, maxSw * maxSh * 4ULL);
        const UINT64 costBytes = std::max<UINT64>(64ULL, ((maxSw * maxSh + 3ULL) / 4ULL) * 4ULL);

        if (!proxyRgba8[0].create(boundDevice.Get(), proxyBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !proxyRgba8[1].create(boundDevice.Get(), proxyBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !fwdSparse.create(boundDevice.Get(), sparseBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !bwdSparse.create(boundDevice.Get(), sparseBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !fwdCost.create(boundDevice.Get(), costBytes, D3D12_RESOURCE_STATE_COMMON) ||
            !bwdCost.create(boundDevice.Get(), costBytes, D3D12_RESOURCE_STATE_COMMON)) {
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
void CudaD3D12Bridge::reset() {
    std::scoped_lock lock(impl_->mutex);
    impl_->release();
}
bool CudaD3D12Bridge::isActive() const noexcept {
    return impl_->activeAtomic.load(std::memory_order_acquire);
}
std::string CudaD3D12Bridge::lastError() const { return impl_->getLastError(); }

void CudaD3D12Bridge::drainDeferredCleanupsOnUnload() noexcept {
    std::vector<DeferredCudaCleanup> remaining;
    {
        std::scoped_lock lock(deferredCudaMutex());
        remaining.swap(deferredCudaCleanups());
    }
    for (auto& item : remaining) {
        if (item.ctx && cuCtxPushCurrent(item.ctx) == CUDA_SUCCESS) {
            destroyDeferredEntryInActiveContext(item, 5000);
            CUcontext prev = nullptr;
            cuCtxPopCurrent(&prev);
        } else {
            // Owning CUDA context is already invalid/destroyed; release Win32 + D3D12 refs cleanly.
            item.closeWinHandlesAndD3D();
        }
    }
    drainDeferredOpticalFlowCleanupsOnUnload();
}

bool CudaD3D12Bridge::canReusePrevProxy(double time, double frameStep, int width, int height,
                                        const Feature18Settings& settings, bool resetHistory,
                                        FlowMethod flowMethod, int flowQuality) const noexcept {
    std::scoped_lock lock(impl_->mutex);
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
    std::scoped_lock lock(impl_->mutex);
    try {
    // Reclaim any CUDA handles deferred by prior UI-thread bridge destruction in this context.
    {
        CUcontext curCtx = nullptr;
        if (cuCtxGetCurrent(&curCtx) == CUDA_SUCCESS && curCtx) {
            drainDeferredCudaCleanups(curCtx);
        }
    }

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

    if (runtime.isDeviceRemoved()) {
        return impl_->fail("D3D12 device removed before CUDA-D3D12 bridge execution");
    }

    // Ensure Feature18Runtime has created its D3D12 device before importing shared handles
    if (!runtime.deviceForPostprocessing() && !runtime.ensureDevice()) {
        return impl_->fail("Failed to initialize D3D12 device: " + runtime.lastError());
    }
    ID3D12Device* dev = runtime.deviceForPostprocessing();
    if (!dev || runtime.isDeviceRemoved()) {
        return impl_->fail("D3D12 device unavailable or removed");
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

    // Serialize cross-stream GPU work: if the host alternates CUDA streams
    // (e.g. Resolve playback lookahead pool), ensure the new stream waits for
    // the previous frame's shared-output copy and fence completion before
    // writing shared input buffers or advancing the monitored D3D12 fence.
    if (!impl_->waitPreviousCopyDone(stream)) {
        return false;
    }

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
        if (!copyDev2D(srcPtr, static_cast<std::size_t>(srcRowBytes), impl_->input.cuPtr,
                       rowBytes)) {
            return impl_->fail("cuMemcpy2DAsync (src -> shared input for Laminar) failed");
        }

        const std::uint64_t s1 = ++impl_->fenceValue;
        const std::uint64_t s2 = ++impl_->fenceValue;
        if (!signalSem(s1)) {
            impl_->recordCopyDone(stream);
            return impl_->fail("cuSignalExternalSemaphoresAsync (Laminar S1) failed");
        }

        GpuLaminarInput lamIn{};
        lamIn.enabled = true;
        lamIn.useCpmLk = (nvofReq->method == FlowMethod::LaminarCpmLk);
        lamIn.quality = nvofReq->laminarQuality;
        lamIn.forceReset = (!nvofReq->hasPrevFrame || resetHistory || !reusePrev);

        if (!runtime.processGpuBuffers(impl_->input.d3d.Get(), impl_->output.d3d.Get(), width,
                                       height, settings, resetHistory, postOptions,
                                       impl_->d3dFence.Get(), s1, s2, false, nullptr, nullptr,
                                       timings, nullptr, gpuTemporal, cacheKey, false, &lamIn)) {
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("Feature18Runtime::processGpuBuffers (Laminar) failed: " +
                               runtime.lastError());
        }

        if (!waitSem(s2)) {
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("cuWaitExternalSemaphoresAsync (Laminar S2) failed");
        }
        if (!copyDev2D(impl_->output.cuPtr, rowBytes, dstPtr,
                       static_cast<std::size_t>(dstRowBytes))) {
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("cuMemcpy2DAsync (shared output -> dst for Laminar) failed");
        }
        impl_->recordCopyDone(stream);

        impl_->recordProxyMetadata(nvofReq->time, width, height, tw, th, settings, nvofReq->method,
                                   nvofReq->laminarQuality);
        impl_->clearError();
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
        RefCopySyncGuard refCopySync{impl_->refCopyEvent, impl_->boundDevice.Get(), false};
        if (needUploadRef) {
            if (!impl_->ensureRefBuffer()) return false;
            if (!copyDev2D(nvofReq->refPtr, static_cast<std::size_t>(nvofReq->refRowBytes),
                           impl_->refInput.cuPtr, rowBytes)) {
                return impl_->fail("cuMemcpy2DAsync (ref -> shared refInput) failed");
            }
            if (impl_->refCopyEvent &&
                cuEventRecord(impl_->refCopyEvent, stream) == CUDA_SUCCESS) {
                refCopySync.active = true;
            }
        }
        if (!copyDev2D(srcPtr, static_cast<std::size_t>(srcRowBytes), impl_->input.cuPtr,
                       rowBytes)) {
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("cuMemcpy2DAsync (src -> shared input) failed");
        }

        const std::uint64_t s1 = ++impl_->fenceValue;
        const std::uint64_t s2 = ++impl_->fenceValue;
        if (!signalSem(s1)) {
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("cuSignalExternalSemaphoresAsync (S1) failed");
        }

        const int currIdx = impl_->currProxyIdx;
        const int prevIdx = 1 - currIdx;

        // Phase A (D3D12): Encode current (and ref on seek) -> proxyFull/input -> pack flat ABGR8
        if (!runtime.prepareGpuProxyPhaseA(
                impl_->input.d3d.Get(), needUploadRef ? impl_->refInput.d3d.Get() : nullptr,
                impl_->proxyRgba8[static_cast<std::size_t>(currIdx)].d3d.Get(),
                needUploadRef ? impl_->proxyRgba8[static_cast<std::size_t>(prevIdx)].d3d.Get()
                              : nullptr,
                width, height, settings, postOptions, impl_->d3dFence.Get(), s1, s2,
                resetHistory)) {
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("prepareGpuProxyPhaseA failed: " + runtime.lastError());
        }

        const bool runNvof = nvofReq->hasPrevFrame && (reusePrev || needUploadRef);
        GpuSparseNvofInput sparseIn{};
        std::uint64_t phaseCWait = s2;

        if (runNvof) {
            // Phase B (CUDA stream): Async GPU NVOF directly on VRAM proxies -> sparse VRAM output
            if (!waitSem(s2)) {
                impl_->invalidatePrevProxy();
                impl_->recordCopyDone(stream);
                return impl_->fail("cuWaitExternalSemaphoresAsync (S2) failed");
            }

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
                impl_->invalidatePrevProxy();
                impl_->recordCopyDone(stream);
                return impl_->fail(std::string("GPU NVOF estimateGpuSparse failed: ") + err.what());
            }

            const std::uint64_t s3 = ++impl_->fenceValue;
            if (!signalSem(s3)) {
                impl_->invalidatePrevProxy();
                impl_->recordCopyDone(stream);
                return impl_->fail("cuSignalExternalSemaphoresAsync (S3) failed");
            }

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
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("Feature18Runtime::processGpuBuffers (Phase C) failed: " +
                               runtime.lastError());
        }

        // Phase D (CUDA stream): Wait S4 -> copy output VRAM -> Resolve dst
        if (!waitSem(s4)) {
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("cuWaitExternalSemaphoresAsync (S4) failed");
        }
        if (!copyDev2D(impl_->output.cuPtr, rowBytes, dstPtr,
                       static_cast<std::size_t>(dstRowBytes))) {
            impl_->invalidatePrevProxy();
            impl_->recordCopyDone(stream);
            return impl_->fail("cuMemcpy2DAsync (shared output -> dst) failed");
        }
        impl_->recordCopyDone(stream);

        // Advance ping-pong slot so current proxy becomes next frame's previous proxy
        impl_->currProxyIdx = prevIdx;
        impl_->recordProxyMetadata(nvofReq->time, width, height, tw, th, settings,
                                   FlowMethod::Nvidia, nvofReq->quality);
        impl_->clearError();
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
        impl_->invalidatePrevProxy();
        impl_->recordCopyDone(stream);
        return impl_->fail("cuSignalExternalSemaphoresAsync failed");
    }

    if (!runtime.processGpuBuffers(impl_->input.d3d.Get(), impl_->output.d3d.Get(), width, height,
                                   settings, resetHistory, postOptions, impl_->d3dFence.Get(),
                                   waitVal, signalVal, false, motionTopLeft,
                                   motionConfidenceTopLeft, timings, nullptr, gpuTemporal, cacheKey,
                                   false)) {
        impl_->invalidatePrevProxy();
        impl_->recordCopyDone(stream);
        return impl_->fail("Feature18Runtime::processGpuBuffers failed: " + runtime.lastError());
    }

    if (!waitSem(signalVal)) {
        impl_->invalidatePrevProxy();
        impl_->recordCopyDone(stream);
        return impl_->fail("cuWaitExternalSemaphoresAsync failed");
    }

    if (!copyDev2D(impl_->output.cuPtr, rowBytes, dstPtr, static_cast<std::size_t>(dstRowBytes))) {
        impl_->invalidatePrevProxy();
        impl_->recordCopyDone(stream);
        return impl_->fail("cuMemcpy2DAsync (shared output -> dst) failed");
    }
    impl_->recordCopyDone(stream);
    impl_->clearError();
    return true;
    } catch (const std::exception& err) {
        impl_->invalidatePrevProxy();
        impl_->recordCopyDone(stream);
        return impl_->fail(std::string("Unhandled CUDA-D3D12 bridge exception: ") + err.what());
    } catch (...) {
        impl_->invalidatePrevProxy();
        impl_->recordCopyDone(stream);
        return impl_->fail("Unhandled unknown CUDA-D3D12 bridge exception");
    }
}

}  // namespace resolve_dlss5
