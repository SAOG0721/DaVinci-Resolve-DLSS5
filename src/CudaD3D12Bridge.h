// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <Windows.h>
#include <cuda.h>

#include <cstdint>
#include <memory>
#include <string>

#include "Feature18Parameters.h"
#include "Feature18Runtime.h"
#include "OpticalFlow.h"

namespace resolve_dlss5 {

struct CudaBridgeNvofRequest {
    bool enabled = false;
    OpticalFlow* opticalFlow = nullptr;
    FlowMethod method = FlowMethod::Nvidia;
    int quality = 2;              // NVOF 1..5
    int laminarQuality = 2;       // Laminar 0=Fast, 1=Balanced, 2=Quality
    CUdeviceptr refPtr = 0;       // Optional previous-frame CUDA device ptr (only needed on seek)
    int refRowBytes = 0;
    bool hasPrevFrame = false;    // False on frame 0 (no previous frame exists)
    double time = 0.0;
    double frameStep = 1.0;
};

// Zero-CPU-copy CUDA <-> D3D12 shared external memory & semaphore bridge.
// Verifies LUID match between Resolve's CUDA context and Feature18Runtime's
// D3D12 device. Synchronizes exclusively via D3D12 shared fence on the caller's
// CUstream (never calls cuCtxSynchronize).
class CudaD3D12Bridge final {
   public:
    CudaD3D12Bridge();
    ~CudaD3D12Bridge();

    CudaD3D12Bridge(const CudaD3D12Bridge&) = delete;
    CudaD3D12Bridge& operator=(const CudaD3D12Bridge&) = delete;

    // Attempts zero-copy GPU execution on Resolve's CUDA buffers.
    // Supports optional GPU-native async NVOF (with ping-pong proxy reuse on sequential frames),
    // optional GPU-native TemporalGpu anti-flicker, and GPU Pass-Suffix Cache.
    // Returns true on success; returns false (with lastError()) if CUDA-D3D12
    // interop is unavailable or LUID mismatches so the caller can fall back.
    bool process(Feature18Runtime& runtime, CUstream stream, CUdeviceptr srcPtr, int srcRowBytes,
                 CUdeviceptr dstPtr, int dstRowBytes, int width, int height,
                 const Feature18Settings& settings, const NeuralPostOptions& postOptions,
                 bool resetHistory, const float* motionTopLeft = nullptr,
                 const float* motionConfidenceTopLeft = nullptr, RuntimeTimings* timings = nullptr,
                 const CudaBridgeNvofRequest* nvofReq = nullptr,
                 const GpuTemporalInput* gpuTemporal = nullptr,
                 const GpuFrameCacheKey* cacheKey = nullptr);

    // Returns true if the bridge already has the packed previous-frame proxy in VRAM
    // for a sequential frame at (time, frameStep, width, height, settings, flowMethod, flowQuality),
    // so the caller can skip fetching the reference clip image from Resolve!
    [[nodiscard]] bool canReusePrevProxy(double time, double frameStep, int width, int height,
                                         const Feature18Settings& settings, bool resetHistory,
                                         FlowMethod flowMethod = FlowMethod::Nvidia,
                                         int flowQuality = -1) const noexcept;

    void reset();
    [[nodiscard]] bool isActive() const noexcept;
    [[nodiscard]] std::string lastError() const;

    // Drains any deferred CUDA/D3D12/NVOF teardown entries cleanly outside DllMain.
    static void drainDeferredCleanupsOnUnload() noexcept;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace resolve_dlss5
