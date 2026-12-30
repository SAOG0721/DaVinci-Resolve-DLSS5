// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "Feature18Parameters.h"

struct ID3D12Device;
struct CUctx_st;
struct CUstream_st;

namespace resolve_dlss5 {
enum class FlowMethod { None = 0, Amd = 1, Nvidia = 2, LaminarDis = 3, LaminarCpmLk = 4 };
enum class FlowUnits { Pixels, Normalized };
// External input is already current-to-previous. A previous-to-current field
// requires spatial inversion; negating it is not a valid conversion.
struct FlowSettings {
    FlowMethod method = FlowMethod::None;
    int amdQuality = 1, nvidiaQuality = 2, laminarQuality = 2;
    bool external = false;
    int xChannel = 0, yChannel = 1;
    FlowUnits units = FlowUnits::Pixels;
    bool yUp = false;
    float scaleX = 1, scaleY = 1;
    bool operator==(const FlowSettings&) const = default;
};
// Dense current-to-previous vectors, full-resolution pixel units, top-left
// row order and positive Y down. Empty fields mean explicit zero motion.
using MotionField = std::vector<float>;
MotionField adaptExternalMotion(std::span<const float> rgbaBottomLeft, int width, int height,
                                const FlowSettings& settings);
std::vector<unsigned char> makeFlowProxy(std::span<const float> rgbaBottomLeft, int width,
                                         int height, const Feature18Settings& settings);

// Sparse GPU output descriptors for zero-CPU-copy CUDA NVOF execution.
struct NvofSparseGpuOutput {
    std::uint64_t fwdSparsePtr = 0;  // CUdeviceptr: sw * sh * 4 bytes (int16x2)
    std::uint64_t bwdSparsePtr = 0;  // CUdeviceptr: sw * sh * 4 bytes (optional)
    std::uint64_t fwdCostPtr = 0;    // CUdeviceptr: sw * sh bytes (uint8, optional)
    std::uint64_t bwdCostPtr = 0;    // CUdeviceptr: sw * sh bytes (uint8, optional)
    int grid = 4;                    // Out: actual NVOF grid (2 or 4)
    int sparseWidth = 0;             // Out: (width + grid - 1) / grid
    int sparseHeight = 0;            // Out: (height + grid - 1) / grid
    bool bidirectional = false;      // Out: true if bwdSparsePtr populated
    bool costEnabled = false;        // Out: true if cost buffers populated
};

class OpticalFlow final {
   public:
    OpticalFlow();
    ~OpticalFlow();
    void setSharedDevice(ID3D12Device* device);
    MotionField estimate(std::span<const float> current, std::span<const float> previous, int width,
                         int height, const Feature18Settings& codec, const FlowSettings& settings);
    // Asynchronous GPU-native NVIDIA Optical Flow on the caller's CUcontext & CUstream.
    // currRgba8 and prevRgba8 are tightly packed top-left ABGR8/RGBA8 device pointers
    // (pitch = width * 4). Never calls cuCtxSynchronize().
    void estimateGpuSparse(CUctx_st* callerContext, CUstream_st* stream,
                           std::uint64_t currRgba8Ptr, std::uint64_t prevRgba8Ptr, int width,
                           int height, int quality, NvofSparseGpuOutput& out);
    // Optional dense confidence [0..1] produced by bidirectional/cost NVOF.
    [[nodiscard]] const std::vector<float>& lastConfidence() const noexcept;
    void reset();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Drains any GPU NVOF sessions/buffers deferred from non-CUDA UI threads.
// Called on plugin unload outside DllMain loader lock.
void drainDeferredOpticalFlowCleanupsOnUnload() noexcept;
}  // namespace resolve_dlss5
