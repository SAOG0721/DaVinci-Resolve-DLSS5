// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <memory>
#include <span>
#include <vector>

#include "Feature18Parameters.h"
struct ID3D12Device;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct ID3D12Fence;
namespace resolve_dlss5 {
class GpuResourcePool;
struct AntiFlickerSettings;
struct TemporalGpuResult {
    std::uint64_t accepted = 0, rejected = 0, bytes = 0;
};
class TemporalGpu {
   public:
    explicit TemporalGpu(ID3D12Device* device,
                         std::shared_ptr<GpuResourcePool> sharedPool = nullptr);
    ~TemporalGpu();
    ID3D12Device* device() const;
    TemporalGpuResult process(int width, int height, const Feature18Settings&,
                              const AntiFlickerSettings&, std::span<const float> original,
                              std::vector<float>& corrected, std::span<const float> motion,
                              float weight, double seconds);

    // Zero-CPU-copy GPU entrypoint: records TemporalShader directly onto the caller's
    // D3D12 command list (must share the same ID3D12Device). All input/output buffers
    // are GPU-resident DEFAULT heap buffers.
    void recordGpu(ID3D12GraphicsCommandList* cmd, int width, int height,
                   const AntiFlickerSettings& settings, ID3D12Resource* currentDeltaBuf,
                   ID3D12Resource* guideBuf, ID3D12Resource* motionBuf,
                   ID3D12Resource* deltaOutBuf, float weight, double seconds, bool resetHistory,
                   ID3D12Fence* externalFence, std::uint64_t fenceValue);

    void markSubmitted(ID3D12Fence* fence, std::uint64_t fenceValue);

    void resetHistory();

   private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
}  // namespace resolve_dlss5
