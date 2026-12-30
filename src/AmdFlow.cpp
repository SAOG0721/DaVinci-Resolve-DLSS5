// SPDX-License-Identifier: GPL-3.0-only
#include "AmdFlow.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <ffx_dx12.h>
#include <ffx_opticalflow.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>

#include "FastHash.h"
#include "ParallelRows.h"

namespace resolve_dlss5 {
using Microsoft::WRL::ComPtr;
std::vector<float> densifyFlow(std::span<const int16_t> sparse, int sw, int sh, int w, int h,
                               int grid, float sx, float sy) {
    if (sw <= 0 || sh <= 0 || w <= 0 || h <= 0 || grid <= 0 ||
        sparse.size() != static_cast<std::size_t>(sw) * sh * 2)
        throw std::invalid_argument("Invalid sparse motion field");
    std::vector<float> result(static_cast<std::size_t>(w) * h * 2);
    auto sample = [&](int x, int y, int c) noexcept {
        return static_cast<float>(sparse[(static_cast<std::size_t>(std::clamp(y, 0, sh - 1)) * sw +
                                          std::clamp(x, 0, sw - 1)) *
                                             2 +
                                         c]);
    };
    parallelRows(h, static_cast<std::size_t>(w) * h, [&](int y) noexcept {
        const float py = (y + .5f) / grid - .5f;
        const int iy = static_cast<int>(std::floor(py));
        const float fy = py - iy;
        for (int x = 0; x < w; ++x) {
            const float px = (x + .5f) / grid - .5f;
            const int ix = static_cast<int>(std::floor(px));
            const float fx = px - ix;
            for (int c = 0; c < 2; ++c)
                result[(static_cast<std::size_t>(y) * w + x) * 2 + c] =
                    std::lerp(std::lerp(sample(ix, iy, c), sample(ix + 1, iy, c), fx),
                              std::lerp(sample(ix, iy + 1, c), sample(ix + 1, iy + 1, c), fx), fy) *
                    (c == 0 ? sx : sy);
        }
    });
    return result;
}
namespace {
void hr(HRESULT value, const char* op) {
    if (FAILED(value))
        throw std::runtime_error(std::string(op) + " failed (HRESULT " +
                                 std::to_string(static_cast<unsigned>(value)) + ")");
}
void ffx(FfxErrorCode value, const char* op) {
    if (value != FFX_OK)
        throw std::runtime_error(std::string(op) + " failed (FidelityFX " + std::to_string(value) +
                                 ")");
}
D3D12_RESOURCE_BARRIER barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                               D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    return b;
}
}  // namespace
struct AmdFlow::Impl {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    uint64_t submitted = 0;
    ComPtr<ID3D12Resource> color, motion, scd, upload, readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT colorFootprint{}, motionFootprint{};
    FfxOpticalflowContext context{};
    bool created = false;
    std::vector<unsigned char> scratch;
    std::array<unsigned char, 32> committedHash{};
    bool hasCommitted = false;
    bool failed = false;
    int width = 0, height = 0, iw = 0, ih = 0, sw = 0, sh = 0, quality = -1;
    ~Impl() {
        if (created) ffxOpticalflowContextDestroy(&context);
        if (event) CloseHandle(event);
    }
    bool isDeviceRemoved() const noexcept {
        if (device && FAILED(device->GetDeviceRemovedReason())) return true;
        if (fence && fence->GetCompletedValue() == std::numeric_limits<std::uint64_t>::max())
            return true;
        return false;
    }
    bool inFlight() const noexcept {
        if (!fence || submitted == 0) return false;
        const auto done = fence->GetCompletedValue();
        if (done == std::numeric_limits<std::uint64_t>::max()) return false;
        if (device && FAILED(device->GetDeviceRemovedReason())) return false;
        return done < submitted;
    }
    bool waitBounded(DWORD timeoutMs) noexcept {
        if (!inFlight()) return true;
        if (event && fence && SUCCEEDED(fence->SetEventOnCompletion(submitted, event))) {
            WaitForSingleObject(event, timeoutMs);
        }
        return !inFlight();
    }
    ComPtr<ID3D12Resource> texture(int w, int h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.Flags = flags;
        ComPtr<ID3D12Resource> resource;
        hr(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                                           D3D12_RESOURCE_STATE_COMMON, nullptr,
                                           IID_PPV_ARGS(&resource)),
           "Allocate AMD optical flow texture");
        return resource;
    }
    ComPtr<ID3D12Resource> buffer(uint64_t size, D3D12_HEAP_TYPE type,
                                  D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = type;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> resource;
        hr(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d, state, nullptr,
                                           IID_PPV_ARGS(&resource)),
           "Allocate AMD optical flow buffer");
        return resource;
    }
    void initialize(int w, int h, int q, ID3D12Device* externalDevice) {
        width = w;
        height = h;
        quality = q;
        iw = q == 0 ? (w + 1) / 2 : w;
        ih = q == 0 ? (h + 1) / 2 : h;
        if (externalDevice) {
            device = externalDevice;
        } else {
            ComPtr<IDXGIFactory6> factory;
            hr(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "Create AMD OF adapter factory");
            for (UINT index = 0;; ++index) {
                ComPtr<IDXGIAdapter1> adapter;
                if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_ADAPTER_DESC1 desc{};
                adapter->GetDesc1(&desc);
                if (desc.VendorId == 0x10DE && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                    SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                                IID_PPV_ARGS(&device))))
                    break;
            }
        }
        if (!device)
            throw std::runtime_error("No compatible NVIDIA D3D12 device for AMD optical flow");
        D3D12_COMMAND_QUEUE_DESC qd{};
        hr(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "Create AMD OF queue");
        hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
           "Create AMD OF allocator");
        hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                     IID_PPV_ARGS(&list)),
           "Create AMD OF command list");
        hr(list->Close(), "Close AMD OF initial list");
        hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)),
           "Create AMD OF fence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) throw std::runtime_error("Create AMD OF event failed");
        scratch.resize(ffxGetScratchMemorySizeDX12(FFX_OPTICALFLOW_CONTEXT_COUNT));
        FfxOpticalflowContextDescription desc{};
        desc.resolution = {static_cast<uint32_t>(iw), static_cast<uint32_t>(ih)};
        ffx(ffxGetInterfaceDX12(&desc.backendInterface, ffxGetDeviceDX12(device.Get()),
                                scratch.data(), scratch.size(), FFX_OPTICALFLOW_CONTEXT_COUNT),
            "Initialize AMD OF backend");
        ffx(ffxOpticalflowContextCreate(&context, &desc), "Create AMD optical flow context");
        created = true;
        FfxOpticalflowSharedResourceDescriptions shared{};
        ffx(ffxOpticalflowGetSharedResourceDescriptions(&context, &shared),
            "Query AMD OF output extent");
        sw = shared.opticalFlowVector.resourceDescription.width;
        sh = shared.opticalFlowVector.resourceDescription.height;
        if (shared.opticalFlowVector.resourceDescription.format !=
            FFX_API_SURFACE_FORMAT_R16G16_SINT)
            throw std::runtime_error("Unexpected AMD OF vector format");
        color =
            texture(iw, ih, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        motion =
            texture(sw, sh, DXGI_FORMAT_R16G16_SINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        const auto& sd = shared.opticalFlowSCD.resourceDescription;
        scd = texture(sd.width, sd.height, DXGI_FORMAT_R32_UINT,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        auto cd = color->GetDesc(), md = motion->GetDesc();
        uint64_t total = 0;
        device->GetCopyableFootprints(&cd, 0, 1, 0, &colorFootprint, nullptr, nullptr, &total);
        upload = buffer(total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        device->GetCopyableFootprints(&md, 0, 1, 0, &motionFootprint, nullptr, nullptr, &total);
        readback = buffer(total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    void wait() {
        if (device) {
            const HRESULT preReason = device->GetDeviceRemovedReason();
            if (FAILED(preReason)) {
                failed = true;
                hr(preReason, "AMD OF device removed");
            }
        }
        const HRESULT sigHr = queue->Signal(fence.Get(), ++submitted);
        if (FAILED(sigHr)) {
            failed = true;
            hr(sigHr, "Signal AMD OF fence");
        }
        const auto done = fence->GetCompletedValue();
        if (done == std::numeric_limits<std::uint64_t>::max()) {
            failed = true;
            const HRESULT reason =
                device ? device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
            hr(FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED, "AMD OF device removed");
        }
        if (device) {
            const HRESULT reason = device->GetDeviceRemovedReason();
            if (FAILED(reason)) {
                failed = true;
                hr(reason, "AMD OF device removed");
            }
        }
        if (done >= submitted) return;
        const HRESULT evHr = fence->SetEventOnCompletion(submitted, event);
        if (FAILED(evHr)) {
            failed = true;
            hr(evHr, "Wait AMD OF fence");
        }
        if (WaitForSingleObject(event, 10000) != WAIT_OBJECT_0) {
            failed = true;
            throw std::runtime_error(
                "AMD optical flow GPU wait failed/timed out; session cannot be reused");
        }
        const auto postDone = fence->GetCompletedValue();
        if (postDone == std::numeric_limits<std::uint64_t>::max() ||
            (device && FAILED(device->GetDeviceRemovedReason()))) {
            failed = true;
            const HRESULT reason =
                device ? device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
            hr(FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED,
               "AMD OF device removed during wait");
        }
    }
    void dispatch(const std::vector<unsigned char>& pixels, bool reset) {
        if (inFlight()) throw std::runtime_error("AMD optical flow GPU work still in flight");
        void* mapped = nullptr;
        D3D12_RANGE noRead{0, 0};
        hr(upload->Map(0, &noRead, &mapped), "Map AMD OF color upload");
        auto* mappedBytes = static_cast<unsigned char*>(mapped);
        if (iw == width && ih == height) {
            parallelRows(ih, static_cast<std::size_t>(iw) * ih, [&](int y) noexcept {
                std::memcpy(mappedBytes + static_cast<std::size_t>(y) * colorFootprint.Footprint.RowPitch,
                            pixels.data() + static_cast<std::size_t>(y) * width * 4,
                            static_cast<std::size_t>(width) * 4);
            });
        } else {
            parallelRows(ih, static_cast<std::size_t>(iw) * ih, [&](int y) noexcept {
                std::vector<unsigned char> rowBuf(static_cast<std::size_t>(iw) * 4);
                const int y0 = y * height / ih;
                const int y1 = std::max(y0 + 1, (y + 1) * height / ih);
                for (int x = 0; x < iw; ++x) {
                    unsigned sum[4]{};
                    unsigned count = 0;
                    const int x0 = x * width / iw;
                    const int x1 = std::max(x0 + 1, (x + 1) * width / iw);
                    for (int yy = y0; yy < y1; ++yy)
                        for (int xx = x0; xx < x1; ++xx) {
                            const auto idx = (static_cast<std::size_t>(yy) * width + xx) * 4;
                            for (int c = 0; c < 4; ++c) sum[c] += pixels[idx + c];
                            ++count;
                        }
                    for (int c = 0; c < 4; ++c)
                        rowBuf[static_cast<std::size_t>(x) * 4 + c] =
                            static_cast<unsigned char>(sum[c] / count);
                }
                std::memcpy(mappedBytes + static_cast<std::size_t>(y) * colorFootprint.Footprint.RowPitch,
                            rowBuf.data(), rowBuf.size());
            });
        }
        upload->Unmap(0, nullptr);
        hr(allocator->Reset(), "Reset AMD OF allocator");
        hr(list->Reset(allocator.Get(), nullptr), "Reset AMD OF list");
        struct ListCloseGuard {
            ID3D12GraphicsCommandList* l = nullptr;
            bool open = true;
            ~ListCloseGuard() {
                if (open && l) l->Close();
            }
        } listGuard{list.Get(), true};
        auto b = barrier(color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = color.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = colorFootprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        b = barrier(color.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        list->ResourceBarrier(1, &b);
        FfxOpticalflowDispatchDescription d{};
        d.commandList = ffxGetCommandListDX12(list.Get());
        d.reset = reset;
        d.color = ffxGetResourceDX12(color.Get(), ffxGetResourceDescriptionDX12(color.Get()),
                                     L"Resolve OF color", FFX_API_RESOURCE_STATE_COMMON);
        d.opticalFlowVector = ffxGetResourceDX12(
            motion.Get(), ffxGetResourceDescriptionDX12(motion.Get(), FFX_API_RESOURCE_USAGE_UAV),
            L"Resolve OF vectors", FFX_API_RESOURCE_STATE_COMMON);
        d.opticalFlowSCD = ffxGetResourceDX12(
            scd.Get(), ffxGetResourceDescriptionDX12(scd.Get(), FFX_API_RESOURCE_USAGE_UAV),
            L"Resolve OF scene change", FFX_API_RESOURCE_STATE_COMMON);
        d.backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        d.minMaxLuminance = {0, 1};
        ffx(ffxOpticalflowContextDispatch(&context, &d), "Dispatch AMD optical flow");
        if (!reset) {
            b = barrier(motion.Get(), D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1, &b);
            dst = {};
            dst.pResource = readback.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = motionFootprint;
            src = {};
            src.pResource = motion.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            b = barrier(motion.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                        D3D12_RESOURCE_STATE_COMMON);
            list->ResourceBarrier(1, &b);
        }
        listGuard.open = false;
        hr(list->Close(), "Close AMD OF dispatch");
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        wait();
    }
    std::vector<float> read() {
        std::vector<int16_t> sparse(static_cast<std::size_t>(sw) * sh * 2);
        void* mapped = nullptr;
        D3D12_RANGE range{0, static_cast<SIZE_T>(readback->GetDesc().Width)};
        hr(readback->Map(0, &range, &mapped), "Read AMD OF motion");
        for (int y = 0; y < sh; ++y)
            std::memcpy(sparse.data() + static_cast<std::size_t>(y) * sw * 2,
                        static_cast<unsigned char*>(mapped) +
                            static_cast<std::size_t>(y) * motionFootprint.Footprint.RowPitch,
                        static_cast<std::size_t>(sw) * 4);
        D3D12_RANGE none{0, 0};
        readback->Unmap(0, &none);
        auto dense = densifyFlow(sparse, sw, sh, iw, ih, 8, static_cast<float>(width) / iw,
                                 static_cast<float>(height) / ih);
        if (iw == width && ih == height) return dense;
        std::vector<float> result(static_cast<std::size_t>(width) * height * 2);
        parallelRows(height, static_cast<std::size_t>(width) * height, [&](int y) noexcept {
            const float py = (y + .5f) * ih / height - .5f;
            const int iy = static_cast<int>(std::floor(py));
            const float fy = py - iy;
            auto sample = [&](int xx, int yy, int c) noexcept {
                return dense[(static_cast<std::size_t>(std::clamp(yy, 0, ih - 1)) * iw +
                              std::clamp(xx, 0, iw - 1)) *
                                 2 +
                             c];
            };
            for (int x = 0; x < width; ++x) {
                const float px = (x + .5f) * iw / width - .5f;
                const int ix = static_cast<int>(std::floor(px));
                const float fx = px - ix;
                for (int c = 0; c < 2; ++c)
                    result[(static_cast<std::size_t>(y) * width + x) * 2 + c] =
                        std::lerp(std::lerp(sample(ix, iy, c), sample(ix + 1, iy, c), fx),
                                  std::lerp(sample(ix, iy + 1, c), sample(ix + 1, iy + 1, c), fx),
                                  fy);
            }
        });
        return result;
    }
};
AmdFlow::AmdFlow() = default;
AmdFlow::~AmdFlow() {
    if (impl_ && impl_->inFlight()) {
        impl_->waitBounded(2000);
    }
}
void AmdFlow::setSharedDevice(ID3D12Device* device) {
    if (sharedDevice_ == device) return;
    reset();
    sharedDevice_ = device;
}
void AmdFlow::reset() noexcept {
    if (!impl_) return;
    if (impl_->inFlight()) {
        impl_->waitBounded(2000);
    }
    if (!impl_->inFlight()) {
        impl_.reset();
    } else {
        impl_->failed = true;
        impl_->hasCommitted = false;
    }
}
std::vector<float> AmdFlow::estimate(const std::vector<unsigned char>& current,
                                     const std::vector<unsigned char>& previous, int w, int h,
                                     int q) {
    if (impl_ && impl_->isDeviceRemoved()) {
        impl_.reset();
    }
    if (impl_ && impl_->inFlight())
        throw std::runtime_error("AMD optical flow session is unavailable after a GPU timeout");
    if (impl_ && impl_->failed) {
        impl_.reset();
    }
    if (!impl_ || impl_->width != w || impl_->height != h || impl_->quality != q) {
        reset();
        if (impl_) {
            throw std::runtime_error("AMD optical flow session is unavailable after a GPU timeout");
        }
        auto candidate = std::make_unique<Impl>();
        candidate->initialize(w, h, q, sharedDevice_);
        impl_ = std::move(candidate);
    }
    const auto prevHash = fastHashSpan(std::span<const unsigned char>(previous));
    const auto currHash = fastHashSpan(std::span<const unsigned char>(current));
    if (!impl_->hasCommitted || impl_->committedHash != prevHash) {
        impl_->dispatch(previous, true);
        for (int i = 0; i < 5; ++i) impl_->dispatch(previous, false);
    }
    try {
        impl_->dispatch(current, false);
        auto result = impl_->read();
        impl_->committedHash = currHash;
        impl_->hasCommitted = true;
        return result;
    } catch (...) {
        impl_->hasCommitted = false;
        throw;
    }
}
}  // namespace resolve_dlss5
