// SPDX-License-Identifier: GPL-3.0-only

#pragma once

#include <Windows.h>

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "Feature18Parameters.h"
#include "NeuralGpuPipeline.h"

struct ID3D12Device;
struct ID3D12CommandQueue;
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct ID3D12Fence;

namespace resolve_dlss5 {

class GpuResourcePool;

// Appends a timestamped line to
// %LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log and OutputDebugString.
void writeDiagnosticLog(const std::string& message) noexcept;

// Queries PE FileVersion of a DLL (returns e.g. "310.9.16.0" or "unknown").
std::string queryFileVersionString(const std::wstring& path) noexcept;

struct RuntimeTimings {
    double lockMs = 0, initializeMs = 0, prepareMs = 0;
    // Wall time includes submission, transfers, queueing, inference and fence
    // waiting. It is not a measurement of pure GPU inference time.
    double submitWaitMs = 0, readbackMs = 0, totalMs = 0;
    bool passCacheHit = false;
    int passesExecuted = 0;
};

struct GpuFrameCacheKey {
    bool valid = false;
    double time = 0.0;
    std::string uniqueId;
    int width = 0;
    int height = 0;
    int flowMethod = 0;
    int flowQuality = 0;
    bool hasRef = false;
    bool operator==(const GpuFrameCacheKey&) const = default;
};

struct GpuSparseNvofInput {
    ID3D12Resource* fwdSparse = nullptr;
    ID3D12Resource* bwdSparse = nullptr;
    ID3D12Resource* fwdCost = nullptr;
    ID3D12Resource* bwdCost = nullptr;
    int grid = 4;
    bool bidirectional = false;
    bool costEnabled = false;
};

struct GpuTemporalInput {
    bool enabled = false;
    bool isFlowPlus = false;
    bool needsMotion = false;
    bool reuseLastDelta = false;
    std::function<void(ID3D12GraphicsCommandList* cmd, ID3D12Resource* currentDeltaBuf,
                       ID3D12Resource* guideBuf, ID3D12Resource* fullMotionBuf,
                       ID3D12Resource* deltaOutBuf, ID3D12Fence* fence, std::uint64_t fenceValue)>
        recordCallback;
    // Optional post-signal callback invoked strictly after queue->Signal succeeds.
    // When set, recordCallback receives (nullptr, 0) so leases are never stamped pre-Signal.
    std::function<void(ID3D12Fence* fence, std::uint64_t fenceValue)> markSubmittedCallback;
};

struct GpuLaminarInput {
    bool enabled = false;
    bool useCpmLk = false;
    int quality = 1;
    bool forceReset = false;
};

// D3D12 Feature 18 backend with unified GPU compute post-processing,
// manual inference scaling (25-100%), pass-suffix caching, and zero-CPU-copy
// GPU buffer entrypoint for Resolve CUDA<->D3D12 interop.
class Feature18Runtime final {
   public:
    Feature18Runtime();
    ~Feature18Runtime();

    Feature18Runtime(const Feature18Runtime&) = delete;
    Feature18Runtime& operator=(const Feature18Runtime&) = delete;

    // CPU-facing path (uploads float RGBA to GPU, runs encode/downsample/NR/
    // detail/upsample/composite on GPU, reads back float RGBA).
    bool process(const float* source, int sourceRowBytes, float* destination,
                 int destinationRowBytes, int width, int height, const Feature18Settings& settings,
                 bool resetHistory, bool returnNeuralProxy = false,
                 const float* motionTopLeft = nullptr, RuntimeTimings* timings = nullptr,
                 const NeuralPostOptions* postOptions = nullptr,
                 const float* motionConfidenceTopLeft = nullptr);

    // Returns true if the GPU pass-suffix cache already holds all NGX pass outputs
    // for this exact frame + settings (so Phase A encode + Phase B NVOF + NGX can be skipped).
    [[nodiscard]] bool canHitGpuPassCache(const GpuFrameCacheKey& key,
                                          const Feature18Settings& settings,
                                          bool resetHistory) const noexcept;

    // Phase A of two-stage async GPU pipeline: encodes sharedHostInput (and optional
    // sharedRefInput on seek/first frame) -> proxyFull/input -> packs flat RGBA8 buffers
    // for zero-copy CUDA NVOF on externalFence waitValue -> signalValue.
    bool prepareGpuProxyPhaseA(ID3D12Resource* sharedHostInput, ID3D12Resource* sharedRefInput,
                               ID3D12Resource* outCurrProxyRgba8,
                               ID3D12Resource* outPrevProxyRgba8, int width, int height,
                               const Feature18Settings& settings,
                               const NeuralPostOptions& postOptions, ID3D12Fence* externalFence,
                               std::uint64_t waitValue, std::uint64_t signalValue,
                               bool resetHistory = false);

    // Zero-CPU-copy GPU buffer path for CUDA<->D3D12 shared buffers.
    // Waits on externalFence (if non-null) at waitValue, executes full GPU
    // pipeline on sharedHostInput -> sharedHostOutput, and signals externalFence
    // at signalValue (does NOT block CPU unless syncCpu == true).
    bool processGpuBuffers(ID3D12Resource* sharedHostInput, ID3D12Resource* sharedHostOutput,
                           int width, int height, const Feature18Settings& settings,
                           bool resetHistory, const NeuralPostOptions& postOptions,
                           ID3D12Fence* externalFence, std::uint64_t waitValue,
                           std::uint64_t signalValue, bool syncCpu = false,
                           const float* motionTopLeft = nullptr,
                           const float* motionConfidenceTopLeft = nullptr,
                           RuntimeTimings* timings = nullptr,
                           const GpuSparseNvofInput* sparseNvof = nullptr,
                           const GpuTemporalInput* gpuTemporal = nullptr,
                           const GpuFrameCacheKey* cacheKey = nullptr,
                           bool proxyAlreadyPrepared = false,
                           const GpuLaminarInput* laminarInput = nullptr);

    [[nodiscard]] std::string lastError() const;
    [[nodiscard]] bool isDeviceRemoved() const noexcept;
    void reset();
    void releaseIdleResources();
    bool ensureDevice();
    [[nodiscard]] ID3D12Device* deviceForPostprocessing() const noexcept;
    [[nodiscard]] std::shared_ptr<GpuResourcePool> resourcePool() const noexcept;
    [[nodiscard]] ID3D12CommandQueue* commandQueue() const noexcept;
    [[nodiscard]] LUID adapterLuid() const noexcept;
    [[nodiscard]] std::string snippetVersion() const;
    [[nodiscard]] std::string runtimeStatus(bool cudaBridgeActive = false) const;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace resolve_dlss5
