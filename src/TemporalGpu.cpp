// SPDX-License-Identifier: GPL-3.0-only
#include "TemporalGpu.h"

#include <Windows.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "AntiFlicker.h"
#include "GpuResourcePool.h"
#include "ParallelRows.h"
#include "Temporalmain.h"
#include "Temporalreduce.h"
namespace resolve_dlss5 {
using Microsoft::WRL::ComPtr;
namespace {
void check(HRESULT result, const char* operation) {
    if (FAILED(result))
        throw std::runtime_error(std::string(operation) + " failed: " + std::to_string(result));
}
D3D12_RESOURCE_DESC buffer(std::uint64_t bytes, bool writable) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = writable ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return d;
}
std::mutex poolsMutex;
std::unordered_map<ID3D12Device*, std::weak_ptr<GpuResourcePool>> pools;
std::shared_ptr<GpuResourcePool> poolFor(ID3D12Device* device) {
    std::scoped_lock lock(poolsMutex);
    std::erase_if(pools, [](const auto& item) { return item.second.expired(); });
    auto pool = pools[device].lock();
    if (!pool) {
        pool = std::make_shared<GpuResourcePool>(device, 1024ULL * 1024 * 1024);
        pools[device] = pool;
    }
    return pool;
}
}  // namespace
struct TemporalGpu::Impl {
    ComPtr<ID3D12Device> device;
    std::shared_ptr<GpuResourcePool> pool;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> main, reduce;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    std::uint64_t value = 0, pending = 0;
    int width = 0, height = 0, index = 0;
    bool failed = false, lowAllocated = false, gpuOnlyAllocated = false;
    GpuResourcePool::Lease current, guide, motion, output, readback, dummyMotion;
    std::array<GpuResourcePool::Lease, 2> histories, guides;
    GpuResourcePool::Lease low, lowGuide;
    ~Impl() {
        if (event) CloseHandle(event);
    }
    bool complete() const {
        if (!pending || !fence) return true;
        const auto done = fence->GetCompletedValue();
        return done == std::numeric_limits<std::uint64_t>::max() || done >= pending ||
               FAILED(device->GetDeviceRemovedReason());
    }
    void ensureCpuQueue() {
        if (queue && allocator && list && fence && event) return;
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
        check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "AF queue");
        check(device->CreateCommandAllocator(desc.Type, IID_PPV_ARGS(&allocator)), "AF allocator");
        check(
            device->CreateCommandList(0, desc.Type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)),
            "AF command list");
        check(list->Close(), "AF initial close");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "AF fence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) throw std::runtime_error("AF fence event creation failed");
    }
    void init(ID3D12Device* d, std::shared_ptr<GpuResourcePool> sharedPool) {
        device = d;
        pool = sharedPool ? std::move(sharedPool) : poolFor(d);
        std::array<D3D12_ROOT_PARAMETER, 13> parameters{};
        for (int i = 0; i < 7; ++i) {
            parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
            parameters[i].Descriptor.ShaderRegister = i;
        }
        for (int i = 0; i < 5; ++i) {
            parameters[i + 7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
            parameters[i + 7].Descriptor.ShaderRegister = i;
        }
        parameters[12].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[12].Constants.Num32BitValues = 8;
        D3D12_ROOT_SIGNATURE_DESC signature{};
        signature.NumParameters = static_cast<UINT>(parameters.size());
        signature.pParameters = parameters.data();
        ComPtr<ID3DBlob> blob, errors;
        check(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors),
              "AF root serialization");
        check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                          IID_PPV_ARGS(&root)),
              "AF root signature");
        auto compile = [&](const void* bytecode, std::size_t size,
                           ComPtr<ID3D12PipelineState>& pipeline) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC p{};
            p.pRootSignature = root.Get();
            p.CS = {bytecode, size};
            check(device->CreateComputePipelineState(&p, IID_PPV_ARGS(&pipeline)), "AF pipeline");
        };
        compile(kTemporalmainBytecode, sizeof(kTemporalmainBytecode), main);
        compile(kTemporalreduceBytecode, sizeof(kTemporalreduceBytecode), reduce);
    }
    void allocateGpuOnly(int w, int h, bool lowMode) {
        if (width == w && height == h && (!lowMode || lowAllocated) && gpuOnlyAllocated &&
            histories[0].get() && guides[0].get() && dummyMotion.get()) {
            return;
        }
        // Release all CPU-path and prior GPU-path leases before allocating new ones so
        // switching CPU -> GPU does not leak 474+ MiB of CPU upload/readback buffers.
        current = {};
        guide = {};
        motion = {};
        output = {};
        readback = {};
        histories = {};
        guides = {};
        low = {};
        lowGuide = {};
        dummyMotion = {};
        width = 0;
        height = 0;
        index = 0;
        lowAllocated = false;
        gpuOnlyAllocated = false;

        const auto count = static_cast<std::uint64_t>(w) * h;
        auto acquire = [&](std::uint64_t bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
                           bool writable = false) {
            return pool->acquire(buffer(bytes, writable), heap, D3D12_HEAP_FLAG_NONE, state);
        };
        std::array<GpuResourcePool::Lease, 2> newHistories, newGuides;
        for (int i = 0; i < 2; ++i) {
            newHistories[i] = acquire(count * 16, D3D12_HEAP_TYPE_DEFAULT,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
            newGuides[i] = acquire(count * 4, D3D12_HEAP_TYPE_DEFAULT,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        }
        const auto lc = lowMode ? static_cast<std::uint64_t>((w + 1) / 2) * ((h + 1) / 2) : 1;
        auto newLow = acquire(lc * 16, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        auto newLowGuide = acquire(lc * 16, D3D12_HEAP_TYPE_DEFAULT,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        auto newDummyMotion = acquire(64, D3D12_HEAP_TYPE_DEFAULT,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        histories = std::move(newHistories);
        guides = std::move(newGuides);
        low = std::move(newLow);
        lowGuide = std::move(newLowGuide);
        dummyMotion = std::move(newDummyMotion);
        width = w;
        height = h;
        index = 0;
        lowAllocated = lowMode;
        gpuOnlyAllocated = true;
    }
    void allocate(int w, int h, bool lowMode) {
        if (width == w && height == h && (!lowMode || lowAllocated) && !gpuOnlyAllocated &&
            current.get()) {
            return;
        }
        // Only completed leases reach the pool. Size/mode changes replace all state atomically.
        current = {};
        guide = {};
        motion = {};
        output = {};
        readback = {};
        dummyMotion = {};
        histories = {};
        guides = {};
        low = {};
        lowGuide = {};
        width = 0;
        height = 0;
        index = 0;
        lowAllocated = false;
        gpuOnlyAllocated = false;

        const auto count = static_cast<std::uint64_t>(w) * h;
        auto acquire = [&](std::uint64_t bytes, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
                           bool writable = false) {
            return pool->acquire(buffer(bytes, writable), heap, D3D12_HEAP_FLAG_NONE, state);
        };
        auto newCurrent =
            acquire(count * 16, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto newGuide =
            acquire(count * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto newMotion =
            acquire(count * 8, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto newOutput = acquire(count * 16, D3D12_HEAP_TYPE_DEFAULT,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
        auto newReadback =
            acquire(count * 16, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        std::array<GpuResourcePool::Lease, 2> newHistories, newGuides;
        for (int i = 0; i < 2; ++i) {
            newHistories[i] = acquire(count * 16, D3D12_HEAP_TYPE_DEFAULT,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
            newGuides[i] = acquire(count * 4, D3D12_HEAP_TYPE_DEFAULT,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        }
        const auto lc = lowMode ? static_cast<std::uint64_t>((w + 1) / 2) * ((h + 1) / 2) : 1;
        auto newLow = acquire(lc * 16, D3D12_HEAP_TYPE_DEFAULT,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        auto newLowGuide = acquire(lc * 16, D3D12_HEAP_TYPE_DEFAULT,
                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true);
        current = std::move(newCurrent);
        guide = std::move(newGuide);
        motion = std::move(newMotion);
        output = std::move(newOutput);
        readback = std::move(newReadback);
        histories = std::move(newHistories);
        guides = std::move(newGuides);
        low = std::move(newLow);
        lowGuide = std::move(newLowGuide);
        width = w;
        height = h;
        index = 0;
        lowAllocated = lowMode;
    }
    void barrier(GpuResourcePool::Lease& lease, D3D12_RESOURCE_STATES before,
                 D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = lease.get();
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        list->ResourceBarrier(1, &b);
        lease.state(after);
    }
    void submitted(std::uint64_t completion) {
        for (auto* lease : {&current, &guide, &motion, &output, &readback, &histories[0],
                            &histories[1], &guides[0], &guides[1], &low, &lowGuide})
            lease->submitted(fence.Get(), completion);
    }
};
TemporalGpu::TemporalGpu(ID3D12Device* device, std::shared_ptr<GpuResourcePool> sharedPool)
    : impl_(std::make_shared<Impl>()) {
    impl_->init(device, std::move(sharedPool));
}
TemporalGpu::~TemporalGpu() {
    // Bounded drain for any pending CPU-queue submission before releasing leases back
    // to GpuResourcePool (which keeps retired resources alive until fence completion).
    // Never retain D3D12 COM objects in a static vector across DllMain teardown.
    if (impl_ && !impl_->complete() && impl_->fence && impl_->event) {
        if (SUCCEEDED(impl_->fence->SetEventOnCompletion(impl_->pending, impl_->event))) {
            WaitForSingleObject(impl_->event, 2000);
        }
    }
}
ID3D12Device* TemporalGpu::device() const { return impl_->device.Get(); }
TemporalGpuResult TemporalGpu::process(int w, int h, const Feature18Settings& color,
                                       const AntiFlickerSettings& settings,
                                       std::span<const float> original,
                                       std::vector<float>& corrected, std::span<const float> motion,
                                       float weight, double dt) {
    auto& p = *impl_;
    if (p.failed) throw std::runtime_error("AF GPU queue needs reset after a failed submission");
    p.ensureCpuQueue();
    const auto count = static_cast<std::size_t>(w) * h;
    const bool lowMode = settings.mode == AntiFlickerMode::LowFrequency;
    p.allocate(w, h, lowMode);
    float* current = nullptr;
    std::uint32_t* guide = nullptr;
    float* vectors = nullptr;
    D3D12_RANGE none{0, 0};
    check(p.current.get()->Map(0, &none, reinterpret_cast<void**>(&current)), "AF current map");
    check(p.guide.get()->Map(0, &none, reinterpret_cast<void**>(&guide)), "AF guide map");
    check(p.motion.get()->Map(0, &none, reinterpret_cast<void**>(&vectors)), "AF motion map");
    parallelRows(h, count, [&](int y) noexcept {
        for (std::size_t i = static_cast<std::size_t>(y) * w, end = i + w; i < end; ++i) {
            Rgb rgb{original[i * 4], original[i * 4 + 1], original[i * 4 + 2]},
                candidate{corrected[i * 4], corrected[i * 4 + 1], corrected[i * 4 + 2]};
            const float alpha = original[i * 4 + 3];
            const bool valid = std::isfinite(rgb[0]) && std::isfinite(rgb[1]) &&
                               std::isfinite(rgb[2]) && std::isfinite(alpha) &&
                               (!color.premultiplied || alpha > 1e-6f);
            for (int c = 0; c < 3; ++c)
                current[i * 4 + c] =
                    color.detail.strength == 0 ? 0 : corrected[i * 4 + c] - original[i * 4 + c];
            if (color.premultiplied)
                for (int c = 0; c < 3; ++c) {
                    rgb[c] = valid ? rgb[c] / alpha : 0;
                    candidate[c] = valid ? candidate[c] / alpha : 0;
                }
            auto g = quantizeNeuralProxy(encodeTemporalGuide(rgb, color));
            g[3] = valid ? 255 : 0;
            std::memcpy(guide + i, g.data(), 4);
            float observed = 1;
            if (settings.mode == AntiFlickerMode::FlowPlus) {
                auto now = encodeTemporalGuide(candidate, color), base = unpackProxy(g);
                float e = std::max({std::abs(now[0] - base[0]), std::abs(now[1] - base[1]),
                                    std::abs(now[2] - base[2])});
                float v = std::clamp((e - .005f) / .015f, 0.f, 1.f);
                observed = v * v * (3 - 2 * v);
            }
            current[i * 4 + 3] = observed;
        }
    });
    if (motion.empty())
        std::memset(vectors, 0, count * 8);
    else
        std::memcpy(vectors, motion.data(), count * 8);
    p.current.get()->Unmap(0, nullptr);
    p.guide.get()->Unmap(0, nullptr);
    p.motion.get()->Unmap(0, nullptr);
    check(p.allocator->Reset(), "AF allocator reset");
    check(p.list->Reset(p.allocator.Get(), p.main.Get()), "AF list reset");
    p.list->SetComputeRootSignature(p.root.Get());
    const int next = 1 - p.index;
    ID3D12Resource* reads[] = {
        p.current.get(),         p.guide.get(), p.motion.get(),  p.histories[p.index].get(),
        p.guides[p.index].get(), p.low.get(),   p.lowGuide.get()};
    ID3D12Resource* writes[] = {p.output.get(), p.histories[next].get(), p.guides[next].get(),
                                p.low.get(), p.lowGuide.get()};
    for (int i = 0; i < 7; ++i)
        p.list->SetComputeRootShaderResourceView(i, reads[i]->GetGPUVirtualAddress());
    for (int i = 0; i < 5; ++i)
        p.list->SetComputeRootUnorderedAccessView(i + 7, writes[i]->GetGPUVirtualAddress());
    struct Constants {
        UINT w, h, mode, useMotion;
        float weight, seconds, strength;
        UINT padding;
    } constants{static_cast<UINT>(w),
                static_cast<UINT>(h),
                static_cast<UINT>(settings.mode),
                needsTemporalMotion(settings.mode) && !motion.empty() ? 1U : 0U,
                weight,
                static_cast<float>(dt),
                settings.strength,
                0};
    p.list->SetComputeRoot32BitConstants(12, 8, &constants, 0);
    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    p.barrier(p.histories[next], read, uav);
    p.barrier(p.guides[next], read, uav);
    if (lowMode) {
        p.barrier(p.low, read, uav);
        p.barrier(p.lowGuide, read, uav);
        p.list->SetPipelineState(p.reduce.Get());
        p.list->Dispatch(((w + 1) / 2 + 7) / 8, ((h + 1) / 2 + 7) / 8, 1);
        p.barrier(p.low, uav, read);
        p.barrier(p.lowGuide, uav, read);
        p.list->SetPipelineState(p.main.Get());
    }
    p.list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    p.barrier(p.histories[next], uav, read);
    p.barrier(p.guides[next], uav, read);
    p.barrier(p.output, uav, D3D12_RESOURCE_STATE_COPY_SOURCE);
    p.list->CopyResource(p.readback.get(), p.output.get());
    p.barrier(p.output, D3D12_RESOURCE_STATE_COPY_SOURCE, uav);
    check(p.list->Close(), "AF list close");
    ID3D12CommandList* lists[] = {p.list.Get()};
    p.queue->ExecuteCommandLists(1, lists);
    p.pending = ++p.value;
    const auto signal = p.queue->Signal(p.fence.Get(), p.pending);
    if (FAILED(signal)) {
        p.pending = 0;
        p.failed = true;
        check(signal, "AF signal");
    }
    p.submitted(p.pending);
    const auto completed = p.fence->GetCompletedValue();
    if (completed == std::numeric_limits<std::uint64_t>::max()) {
        p.failed = true;
        check(p.device->GetDeviceRemovedReason(), "AF device status");
        throw std::runtime_error("AF GPU device removed");
    }
    if (completed < p.pending) {
        const auto eventStatus = p.fence->SetEventOnCompletion(p.pending, p.event);
        if (FAILED(eventStatus)) {
            p.failed = true;
            check(eventStatus, "AF completion event");
        }
        if (WaitForSingleObject(p.event, 10000) != WAIT_OBJECT_0) {
            p.failed = true;
            throw std::runtime_error("AF GPU completion timed out");
        }
    }
    check(p.device->GetDeviceRemovedReason(), "AF device status");
    const float* result = nullptr;
    D3D12_RANGE range{0, count * 16};
    check(p.readback.get()->Map(0, &range, reinterpret_cast<void**>(const_cast<float**>(&result))),
          "AF readback map");
    TemporalGpuResult stats;
    std::atomic<std::uint64_t> accepted = 0;
    parallelRows(h, count, [&](int y) noexcept {
        std::uint64_t good = 0;
        for (std::size_t i = static_cast<std::size_t>(y) * w, end = i + w; i < end; ++i) {
            good += result[i * 4 + 3] > 0;
            for (int c = 0; c < 3; ++c) {
                const float base = original[i * 4 + c], delta = result[i * 4 + c];
                const float value = base + delta;
                corrected[i * 4 + c] = std::isfinite(value) ? (delta == 0 ? base : value)
                                                            : (std::isfinite(base) ? base : 0);
            }
            corrected[i * 4 + 3] = original[i * 4 + 3];
        }
        accepted.fetch_add(good, std::memory_order_relaxed);
    });
    p.readback.get()->Unmap(0, &none);
    p.index = next;
    p.pending = 0;
    stats.accepted = accepted.load();
    stats.rejected = count - stats.accepted;
    stats.bytes = p.pool->stats().bytes;
    return stats;
}

void TemporalGpu::markSubmitted(ID3D12Fence* fence, std::uint64_t fenceValue) {
    if (!impl_ || !fence || fenceValue == 0) return;
    auto& p = *impl_;
    for (auto* lease : {&p.histories[0], &p.histories[1], &p.guides[0], &p.guides[1], &p.low,
                        &p.lowGuide, &p.dummyMotion}) {
        lease->submitted(fence, fenceValue);
    }
}

void TemporalGpu::resetHistory() {
    auto& p = *impl_;
    p.index = 0;
}

void TemporalGpu::recordGpu(ID3D12GraphicsCommandList* cmd, int w, int h,
                            const AntiFlickerSettings& settings, ID3D12Resource* currentDeltaBuf,
                            ID3D12Resource* guideBuf, ID3D12Resource* motionBuf,
                            ID3D12Resource* deltaOutBuf, float weight, double dt,
                            bool resetHistory, ID3D12Fence* externalFence,
                            std::uint64_t fenceValue) {
    auto& p = *impl_;
    const bool lowMode = settings.mode == AntiFlickerMode::LowFrequency;
    p.allocateGpuOnly(w, h, lowMode);
    if (resetHistory) {
        weight = 0.0f;
    }

    auto emitBarrier = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES before,
                           D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmd->ResourceBarrier(1, &b);
    };
    auto emitLeaseBarrier = [&](GpuResourcePool::Lease& lease, D3D12_RESOURCE_STATES before,
                                D3D12_RESOURCE_STATES after) {
        emitBarrier(lease.get(), before, after);
        lease.state(after);
    };

    cmd->SetComputeRootSignature(p.root.Get());
    const int next = 1 - p.index;
    ID3D12Resource* motRes = motionBuf ? motionBuf : p.dummyMotion.get();
    ID3D12Resource* reads[] = {currentDeltaBuf,        guideBuf,     motRes,
                               p.histories[p.index].get(), p.guides[p.index].get(),
                               p.low.get(),            p.lowGuide.get()};
    ID3D12Resource* writes[] = {deltaOutBuf, p.histories[next].get(), p.guides[next].get(),
                                p.low.get(), p.lowGuide.get()};
    for (int i = 0; i < 7; ++i)
        cmd->SetComputeRootShaderResourceView(i, reads[i]->GetGPUVirtualAddress());
    for (int i = 0; i < 5; ++i)
        cmd->SetComputeRootUnorderedAccessView(i + 7, writes[i]->GetGPUVirtualAddress());

    struct Constants {
        UINT w, h, mode, useMotion;
        float weight, seconds, strength;
        UINT padding;
    } constants{static_cast<UINT>(w),
                static_cast<UINT>(h),
                static_cast<UINT>(settings.mode),
                needsTemporalMotion(settings.mode) && motionBuf != nullptr ? 1U : 0U,
                weight,
                static_cast<float>(dt),
                settings.strength,
                0};
    cmd->SetComputeRoot32BitConstants(12, 8, &constants, 0);

    constexpr auto read = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                   uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    emitLeaseBarrier(p.histories[next], read, uav);
    emitLeaseBarrier(p.guides[next], read, uav);
    if (lowMode) {
        emitLeaseBarrier(p.low, read, uav);
        emitLeaseBarrier(p.lowGuide, read, uav);
        cmd->SetPipelineState(p.reduce.Get());
        cmd->Dispatch(((w + 1) / 2 + 7) / 8, ((h + 1) / 2 + 7) / 8, 1);
        emitLeaseBarrier(p.low, uav, read);
        emitLeaseBarrier(p.lowGuide, uav, read);
    }
    cmd->SetPipelineState(p.main.Get());
    cmd->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
    emitLeaseBarrier(p.histories[next], uav, read);
    emitLeaseBarrier(p.guides[next], uav, read);

    D3D12_RESOURCE_BARRIER uavBar{};
    uavBar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    uavBar.UAV.pResource = deltaOutBuf;
    cmd->ResourceBarrier(1, &uavBar);

    if (externalFence && fenceValue > 0) {
        markSubmitted(externalFence, fenceValue);
    }
    p.index = next;
}
}  // namespace resolve_dlss5
