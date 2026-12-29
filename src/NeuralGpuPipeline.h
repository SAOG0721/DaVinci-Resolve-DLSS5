// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d3d12.h>

#include <array>
#include <cstdint>
#include <memory>

#include "Feature18Parameters.h"

namespace resolve_dlss5 {

class GpuResourcePool;

struct NeuralPostOptions {
    int outputView = 0;       // 0=Processed, 1=Difference x10, 2=Split View, 3=Original
    float outputMix = 1.0f;
    float splitPosition = 0.5f;
    bool flipY = true;        // true = OFX bottom-left host buffers
    bool writeGuide = false;  // true = emit RGBA8 guide buffer for TemporalGpu
};

// D3D12 compute pipeline sharing the Feature18Runtime device & resource pool.
// Handles host-to-proxy encoding, Lanczos2 downsampling, guidance downsampling,
// Magpie 0.6.14 residual detail/Oklab/frequency/diagnostics, Catmull-Rom
// upsampling, host compositing, output views, and fast GPU content hashing.
class NeuralGpuPipeline final {
   public:
    NeuralGpuPipeline(ID3D12Device* device, std::shared_ptr<GpuResourcePool> pool);
    ~NeuralGpuPipeline();

    NeuralGpuPipeline(const NeuralGpuPipeline&) = delete;
    NeuralGpuPipeline& operator=(const NeuralGpuPipeline&) = delete;

    // Record host float4 RGBA -> ProxyFull (R8G8B8A8_UNORM top-left) and
    // optional RGBA8 Guide buffer (host order) for TemporalGpu.
    void recordEncodeHostToProxy(ID3D12GraphicsCommandList* cmd, ID3D12Resource* hostInputBuffer,
                                 ID3D12Resource* proxyFullTex, ID3D12Resource* guideOutBuffer,
                                 int sourceWidth, int sourceHeight,
                                 const Feature18Settings& settings, const NeuralPostOptions& opts);

    // Record Lanczos2 separable downsample ProxyFull -> ReducedColor (if target < source).
    void recordDownsampleColor(ID3D12GraphicsCommandList* cmd, ID3D12Resource* proxyFullTex,
                               ID3D12Resource* reducedColorTex, int sourceWidth, int sourceHeight,
                               int targetWidth, int targetHeight);

    // Record motion FP32 buffer -> R16G16_FLOAT texture at TargetExtent (with area/confidence downsample).
    void recordDownsampleGuidance(ID3D12GraphicsCommandList* cmd, ID3D12Resource* motionBuffer,
                                  ID3D12Resource* confidenceBuffer, ID3D12Resource* motionOutTex,
                                  int sourceWidth, int sourceHeight, int targetWidth,
                                  int targetHeight, bool hasMotion, bool hasConfidence);

    // Record Magpie 0.6.14 PrepareResidual -> Catmull-Rom Upsample -> CompositeToHostVertical.
    void recordDetailAndComposite(ID3D12GraphicsCommandList* cmd, ID3D12Resource* hostInputBuffer,
                                  ID3D12Resource* proxyFullTex, ID3D12Resource* reducedColorTex,
                                  ID3D12Resource* reducedDenoisedTex,
                                  ID3D12Resource* hostOutputBuffer, int sourceWidth,
                                  int sourceHeight, int targetWidth, int targetHeight,
                                  const Feature18Settings& settings, const NeuralPostOptions& opts);

    // Record standalone ApplyOutputView (for post-TemporalGpu mix & compare modes).
    // When addDeltaMode is true, hostProcessedBuffer holds TemporalGpu's stabilized delta.
    void recordApplyOutputView(ID3D12GraphicsCommandList* cmd, ID3D12Resource* hostOriginalBuffer,
                               ID3D12Resource* hostProcessedBuffer,
                               ID3D12Resource* hostOutputBuffer, int sourceWidth, int sourceHeight,
                               const NeuralPostOptions& opts, bool addDeltaMode = false);

    // Record fast GPU 256-bit content fingerprint into 32-byte RWByteAddressBuffer (zeroed first).
    void recordHashBuffer(ID3D12GraphicsCommandList* cmd, ID3D12Resource* hostInputBuffer,
                          ID3D12Resource* hashUavBuffer, int sourceWidth, int sourceHeight);

    // Pack TargetExtent Texture2D proxy into flat ABGR8 uint buffer for zero-copy CUDA NVOF.
    void recordPackProxyToLinearRgba8(ID3D12GraphicsCommandList* cmd, ID3D12Resource* proxyTex,
                                      ID3D12Resource* linearRgba8Out, int targetWidth,
                                      int targetHeight);

    // Densify GPU sparse NVOF outputs into TargetExtent R16G16_FLOAT motion texture and
    // optional full-resolution SourceExtent float2 buffer for GPU TemporalGpu.
    void recordDensifyNvofToMotion(ID3D12GraphicsCommandList* cmd, ID3D12Resource* fwdSparseBuf,
                                   ID3D12Resource* bwdSparseBuf, ID3D12Resource* fwdCostBuf,
                                   ID3D12Resource* bwdCostBuf, ID3D12Resource* motionOutTex,
                                   ID3D12Resource* fullMotionOutBuf, int sourceWidth,
                                   int sourceHeight, int targetWidth, int targetHeight, int grid,
                                   bool bidirectional, bool hasCost);

    // Generate TemporalGpu CurrentDelta (float4) and Guide (uint) entirely on GPU.
    void recordPrepareTemporalInput(ID3D12GraphicsCommandList* cmd, ID3D12Resource* hostOrigBuf,
                                    ID3D12Resource* hostCorrBuf, ID3D12Resource* currentDeltaOutBuf,
                                    ID3D12Resource* guideOutBuf, int sourceWidth, int sourceHeight,
                                    const Feature18Settings& settings, bool isFlowPlus);

    // Copy/bilinearly upsample a flow Texture2D<float2> (e.g. Laminar R16G16_FLOAT) into
    // TemporalGpu's SourceExtent RWStructuredBuffer<float2> (top-left row order, source pixels).
    void recordCopyMotionTexToBuffer(ID3D12GraphicsCommandList* cmd, ID3D12Resource* motionTex,
                                     ID3D12Resource* fullMotionOutBuf, int flowWidth,
                                     int flowHeight, int sourceWidth, int sourceHeight);

    // Mark transient scratch leases submitted on fence so pool can reclaim safely.
    void markSubmitted(ID3D12Fence* fence, std::uint64_t fenceValue);

    void resetScratch();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace resolve_dlss5
