// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <Windows.h>

#include <memory>
#include <string>

#include "OpticalFlow.h"

struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12Resource;

namespace resolve_dlss5 {

// Project Laminar v0.5.0 optical flow wrapper supporting:
//  1) Zero-CPU-copy D3D12 <-> D3D11 shared-fence execution (prepareSharedInputs + executeShared)
//  2) CPU-staged RGBA8 fallback estimation (estimate)
// Destructor and reset() never invoke D3D11 context calls and are safe on Resolve's UI thread.
class LaminarFlow final {
   public:
    LaminarFlow();
    ~LaminarFlow();

    LaminarFlow(const LaminarFlow&) = delete;
    LaminarFlow& operator=(const LaminarFlow&) = delete;

    // Binds a D3D12 device and creates a matching ID3D11Device5 / ID3D11DeviceContext4
    // (without D3D11_CREATE_DEVICE_SINGLETHREADED) plus a shared D3D12 <-> D3D11 fence.
    void setSharedDevice(ID3D12Device* d3d12Device, LUID adapterLuid);

    // Allocates/caches two D3D12_HEAP_FLAG_SHARED R8G8B8A8_UNORM input textures initially in
    // D3D12_RESOURCE_STATE_COMMON, opened on D3D11 as Texture2D + SRV.
    // Returned pointers are borrowed (non-owning) and remain valid until resize or destruction.
    bool prepareSharedInputs(int width, int height, ID3D12Resource** outCurrD3D12,
                             ID3D12Resource** outPrevD3D12);

    // Executes Laminar on the shared D3D11 context synchronized against d3d12Queue via the
    // internal shared fence. Callers must leave shared inputs in D3D12_RESOURCE_STATE_COMMON
    // prior to calling. Returns a borrowed R16G16_FLOAT motion texture in
    // D3D12_RESOURCE_STATE_COMMON (CurrentToPrevious, top-left, +Y down, pixel units).
    bool executeShared(ID3D12CommandQueue* d3d12Queue, int width, int height, bool useCpmLk,
                       int quality, bool feedPrevFirst, bool forceReset,
                       ID3D12Resource** outMotionD3D12);

    // CPU fallback path: uploads RGBA8 frames, executes Laminar on D3D11 (creating a standalone
    // device if setSharedDevice was not called), and reads back dense float2 MotionField.
    MotionField estimate(const unsigned char* currRgba8, const unsigned char* prevRgba8, int width,
                         int height, bool useCpmLk, int quality, bool reusePrev = false);

    // Thread-safe deferred history reset (never calls D3D11 context; safe on UI thread).
    void reset();

    [[nodiscard]] const std::string& lastError() const noexcept;

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace resolve_dlss5
