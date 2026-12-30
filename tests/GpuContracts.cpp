// SPDX-License-Identifier: GPL-3.0-only
#include <algorithm>
#include <array>
#include <cmath>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include <cuda.h>

#include "AntiFlicker.h"
#include "ColorPipeline.h"
#include "CudaD3D12Bridge.h"
#include "Feature18Runtime.h"
#include "GpuResourcePool.h"
#include "OpticalFlow.h"
#include "TemporalGpu.h"
using namespace resolve_dlss5;
using Microsoft::WRL::ComPtr;
void require(bool x, const char* message) {
    if (!x) throw std::runtime_error(message);
}
int main(int argc, char** argv) try {
    bool enableD3d12Debug = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--d3d12-debug") enableD3d12Debug = true;
    }
    if (enableD3d12Debug) {
        ComPtr<ID3D12Debug> debugController;
        require(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController))),
                "D3D12GetDebugInterface failed (d3d12SDKLayers unavailable)");
        debugController->EnableDebugLayer();
        std::cout << "D3D12 Debug Layer enabled\n";
    }
    auto drainInfoQueue = [](ID3D12Device* dev, const char* label, size_t& errCount,
                             size_t& warnCount) {
        if (!dev) return;
        ComPtr<ID3D12InfoQueue> iq;
        if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&iq))) || !iq) return;
        const UINT64 count = iq->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T len = 0;
            if (FAILED(iq->GetMessage(i, nullptr, &len)) || len == 0) continue;
            std::vector<char> buf(len);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            if (FAILED(iq->GetMessage(i, msg, &len))) continue;
            if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                ++errCount;
                std::cerr << "[D3D12-ERROR][" << label << "][id=" << msg->ID << "] "
                          << (msg->pDescription ? msg->pDescription : "") << '\n';
            } else if (msg->Severity == D3D12_MESSAGE_SEVERITY_WARNING) {
                ++warnCount;
            }
        }
        iq->ClearStoredMessages();
    };
    ComPtr<ID3D12Device> device;
    require(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))),
            "D3D12 test device unavailable");
    auto pool = std::make_shared<GpuResourcePool>(device.Get(), 4 * 1024 * 1024);
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = 65536;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Fence> fence;
    require(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))),
            "Fence unavailable");
    auto first = pool->acquire(desc, D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ);
    auto* originalResource = first.get();
    const auto originalGeneration = first.generation();
    first.submitted(fence.Get(), 1);
    first = {};
    auto second = pool->acquire(desc, D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_NONE,
                                D3D12_RESOURCE_STATE_GENERIC_READ);
    require(second.get() != originalResource, "In-flight GPU lease was reused");
    require(SUCCEEDED(fence->Signal(1)), "Cannot complete synthetic consumer fence");
    auto third = pool->acquire(desc, D3D12_HEAP_TYPE_UPLOAD, D3D12_HEAP_FLAG_NONE,
                               D3D12_RESOURCE_STATE_GENERIC_READ);
    require(third.get() == originalResource && third.generation() != originalGeneration,
            "Completed lease not reused with new generation");
    require(pool->stats().hits == 1 && pool->stats().allocations == 2,
            "Pool hit/allocation counters wrong");
    // Real D3D resources and real fences above; the unresolved consumer fence
    // is deliberate and has no queued GPU workload. No NGX substitute is used.
    Feature18Runtime runtime, other;
    constexpr int w = 640, h = 360;
    std::vector<float> input(static_cast<size_t>(w) * h * 4), output(input.size());
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            size_t i = (static_cast<size_t>(y) * w + x) * 4;
            input[i] = .501234f + .1f * std::sin(x * .11f);
            input[i + 1] = .1f + y / 359.f;
            input[i + 2] = -.002f + x / 639.f;
            input[i + 3] = x % 4 == 0 ? 0.f : x % 4 == 1 ? .25f : 1;
        }
    for (int count : {1, 2, 3, 2, 1})
        for (auto encoding :
             {InputEncoding::SdrSrgb, InputEncoding::SdrRec709, InputEncoding::Pq,
              InputEncoding::Hlg, InputEncoding::LinearScRgb, InputEncoding::LinearRec2020}) {
            Feature18Settings s;
            s.passCount = count;
            s.inputEncoding = encoding;
            s.premultiplied = true;
            s.detail.hueProtection = .3f;
            s.detail.darkProtection = .1f;
            s.detail.compression = .5f;
            s.detail.lowFrequency = .8f;
            s.detail.highFrequency = 1.2f;
            s.additionalPasses[0].intensity = .8f;
            s.additionalPasses[1].intensity = .6f;
            require(runtime.process(input.data(), w * 16, output.data(), w * 16, w, h, s, true),
                    runtime.lastError().c_str());
            for (size_t i = 0; i < input.size(); ++i) {
                if (i % 4 == 3)
                    require(output[i] == input[i], "Premult source alpha changed");
                else
                    require(std::isfinite(output[i]), "SDR/HDR multi-pass output nonfinite");
            }
        }
    Feature18Settings s;
    require(other.process(input.data(), w * 16, output.data(), w * 16, w, h, s, true),
            other.lastError().c_str());
    runtime.reset();
    require(other.process(input.data(), w * 16, output.data(), w * 16, w, h, s, false),
            "Releasing sibling destroyed active NGX session");
    // Equivalent logical source represented with negative OFX strides.
    std::vector<float> flipped(input.size()), positive(input.size()), negative(input.size());
    for (int y = 0; y < h; ++y)
        std::copy_n(input.data() + static_cast<size_t>(y) * w * 4, w * 4,
                    flipped.data() + static_cast<size_t>(h - 1 - y) * w * 4);
    runtime.reset();
    require(runtime.process(input.data(), w * 16, positive.data(), w * 16, w, h, s, true),
            "Positive-stride processing failed");
    runtime.reset();
    require(runtime.process(flipped.data() + static_cast<size_t>(h - 1) * w * 4, -w * 16,
                            negative.data() + static_cast<size_t>(h - 1) * w * 4, -w * 16, w, h, s,
                            true),
            "Negative-stride processing failed");
    float maximum = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w * 4; ++x)
            maximum =
                std::max(maximum, std::abs(positive[static_cast<size_t>(y) * w * 4 + x] -
                                           negative[static_cast<size_t>(h - 1 - y) * w * 4 + x]));
    require(maximum < 2e-6f, "Negative OFX stride changes logical result");
    for (const auto extent : {std::pair{480, 270}, std::pair{288, 162}}) {
        const auto [pw, ph] = extent;
        std::vector<float> padded(static_cast<size_t>(pw) * ph * 4, .4f), result(padded.size());
        for (size_t i = 3; i < padded.size(); i += 4) padded[i] = 1;
        require(
            runtime.process(padded.data(), pw * 16, result.data(), pw * 16, pw, ph, s, true, true),
            "Unaligned-width readback failed");
        require(
            runtime.process(padded.data(), pw * 16, result.data(), pw * 16, pw, ph, s, false, true),
            "Repeated unaligned-width readback failed");
        for (float value : result)
            require(std::isfinite(value), "Padded readback returned nonfinite data");
    }

    // --- v0.5.0 GPU Contracts: ModelPreset 0/1/2, Inference Scale, Pass-Suffix Cache, CUDA-D3D12 Bridge ---
    {
        Feature18Runtime rt;
        std::vector<float> outA(input.size()), outB(input.size());
        // 1. ModelPreset 0 (Auto), 1 (HT), 2 (CC Small FP8)
        for (auto mp : {ModelPreset::Automatic, ModelPreset::Ht, ModelPreset::CcSmallFp8}) {
            Feature18Settings ms;
            ms.modelPreset = mp;
            require(rt.process(input.data(), w * 16, outA.data(), w * 16, w, h, ms, true),
                    rt.lastError().c_str());
            for (float v : outA) require(std::isfinite(v), "ModelPreset output nonfinite");
        }

        // 2. Manual Inference Scale 50%, 75%, 100%
        for (int scale : {50, 75, 100}) {
            Feature18Settings sc;
            sc.inferenceScalePercent = scale;
            sc.detail.midtone = 1.2f;
            sc.detail.chromaProtection = 0.25f;
            sc.detail.lowFrequency = 0.9f;
            sc.detail.highFrequency = 1.1f;
            require(rt.process(input.data(), w * 16, outA.data(), w * 16, w, h, sc, true),
                    rt.lastError().c_str());
            for (size_t i = 0; i < input.size(); ++i) {
                if (i % 4 == 3)
                    require(outA[i] == input[i], "Scaled alpha changed");
                else
                    require(std::isfinite(outA[i]), "Scaled output nonfinite");
            }
        }

        // 3. Pass-Suffix Cache hit on post-only detail change (0 NGX passes executed)
        Feature18Settings cacheS;
        cacheS.inferenceScalePercent = 100;
        RuntimeTimings t1, t2;
        require(rt.process(input.data(), w * 16, outA.data(), w * 16, w, h, cacheS, true, false,
                           nullptr, &t1),
                rt.lastError().c_str());
        require(!t1.passCacheHit && t1.passesExecuted == 1, "First frame must run Pass 1");
        cacheS.detail.strength = 0.5f;
        cacheS.detail.chromaProtection = 0.5f;
        require(rt.process(input.data(), w * 16, outB.data(), w * 16, w, h, cacheS, false, false,
                           nullptr, &t2),
                rt.lastError().c_str());
        require(t2.passCacheHit && t2.passesExecuted == 0,
                "Post-only edit must hit GPU pass-suffix cache with 0 NGX calls");

        // 4. CUDA <-> D3D12 Zero-Copy Bridge end-to-end test
        require(cuInit(0) == CUDA_SUCCESS, "cuInit failed");
        CUdevice cuDev = 0;
        require(cuDeviceGet(&cuDev, 0) == CUDA_SUCCESS, "cuDeviceGet failed");
        CUcontext cuCtx = nullptr;
        require(cuCtxCreate(&cuCtx, 0, cuDev) == CUDA_SUCCESS, "cuCtxCreate failed");
        CUstream stream = nullptr;
        require(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING) == CUDA_SUCCESS,
                "cuStreamCreate failed");
        const size_t bytes = input.size() * sizeof(float);
        CUdeviceptr dSrc = 0, dDst = 0;
        require(cuMemAlloc(&dSrc, bytes) == CUDA_SUCCESS && cuMemAlloc(&dDst, bytes) == CUDA_SUCCESS,
                "cuMemAlloc failed");
        require(cuMemcpyHtoDAsync(dSrc, input.data(), bytes, stream) == CUDA_SUCCESS,
                "cuMemcpyHtoDAsync failed");

        CudaD3D12Bridge bridge;
        OpticalFlow gpuFlow;
        Feature18Settings cudaS;
        cudaS.inferenceScalePercent = 75;
        cudaS.detail.midtone = 1.1f;
        NeuralPostOptions postOpts;
        postOpts.flipY = true;

        // 4a. Zero-copy CUDA-D3D12 + GPU NVOF sequential frames (prevProxy reuse!)
        GpuFrameCacheKey gpuKey{};
        gpuKey.valid = true;
        gpuKey.time = 10.0;
        gpuKey.uniqueId = "f10";
        gpuKey.width = w;
        gpuKey.height = h;
        gpuKey.flowMethod = 2;
        gpuKey.flowQuality = 2;
        gpuKey.hasRef = false;
        CudaBridgeNvofRequest nvof0{};
        nvof0.enabled = true;
        nvof0.opticalFlow = &gpuFlow;
        nvof0.quality = 2;
        nvof0.hasPrevFrame = false;
        nvof0.time = 10.0;
        nvof0.frameStep = 1.0;
        require(bridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, cudaS, postOpts, true,
                               nullptr, nullptr, nullptr, &nvof0, nullptr, &gpuKey),
                bridge.lastError().c_str());
        require(bridge.canReusePrevProxy(11.0, 1.0, w, h, cudaS, false),
                "Bridge must advertise prevProxy reuse on sequential frame 11");

        gpuKey.time = 11.0;
        gpuKey.uniqueId = "f11";
        gpuKey.hasRef = true;
        CudaBridgeNvofRequest nvof1 = nvof0;
        nvof1.hasPrevFrame = true;
        nvof1.time = 11.0;
        RuntimeTimings nvofT1;
        require(bridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, cudaS, postOpts, false,
                               nullptr, nullptr, &nvofT1, &nvof1, nullptr, &gpuKey),
                bridge.lastError().c_str());
        require(!nvofT1.passCacheHit && nvofT1.passesExecuted == 1,
                "Sequential GPU NVOF frame 11 must execute Pass 1");

        // 4b. Same-frame post-only tweak must hit GPU Pass-Suffix Cache (0 NGX calls, skips NVOF!)
        cudaS.detail.strength = 0.65f;
        RuntimeTimings nvofT2;
        require(rt.canHitGpuPassCache(gpuKey, cudaS, false),
                "GPU Pass-Suffix Cache must match same-frame detail edit");
        require(bridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, cudaS, postOpts, false,
                               nullptr, nullptr, &nvofT2, &nvof1, nullptr, &gpuKey),
                bridge.lastError().c_str());
        require(nvofT2.passCacheHit && nvofT2.passesExecuted == 0,
                "Same-frame GPU tweak must hit GPU pass-suffix cache with 0 NGX passes");

        std::vector<float> cudaOut(input.size());
        require(cuMemcpyDtoHAsync(cudaOut.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                    cuStreamSynchronize(stream) == CUDA_SUCCESS,
                "CUDA readback failed");
        for (size_t i = 0; i < input.size(); ++i) {
            if (i % 4 == 3)
                require(cudaOut[i] == input[i], "CUDA bridge altered alpha");
            else
                require(std::isfinite(cudaOut[i]), "CUDA bridge output nonfinite");
        }

        // --- v0.6.0 GPU Contracts ---
        // 5. Single-pass zero-copy Laminar DIS++ & CPM-LK (refPtr=0) + sequential reuse +
        //    real non-zero motion verification + GPU TemporalGpu + Pass-Suffix Cache hit WITH AF!
        {
            constexpr int shiftDx = 6;
            std::vector<float> refHost(input.size()), shiftedHost(input.size());
            std::uint32_t seed = 987654321u;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    seed ^= seed << 13;
                    seed ^= seed >> 17;
                    seed ^= seed << 5;
                    const size_t i = (static_cast<size_t>(y) * w + x) * 4;
                    const float v = 0.12f + 0.76f * ((seed & 65535u) / 65535.0f);
                    refHost[i + 0] = v;
                    refHost[i + 1] = std::clamp(v * 0.9f + 0.05f, 0.0f, 1.0f);
                    refHost[i + 2] = std::clamp(1.0f - v * 0.7f, 0.0f, 1.0f);
                    refHost[i + 3] = (x % 4 == 0) ? 0.5f : 1.0f;
                }
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const int sx = std::clamp(x - shiftDx, 0, w - 1);
                    const size_t dstIdx = (static_cast<size_t>(y) * w + x) * 4;
                    const size_t srcIdx = (static_cast<size_t>(y) * w + sx) * 4;
                    std::copy_n(refHost.data() + srcIdx, 3, shiftedHost.data() + dstIdx);
                    shiftedHost[dstIdx + 3] = refHost[dstIdx + 3];
                }
            CUdeviceptr dRef = 0, dShifted = 0;
            require(cuMemAlloc(&dRef, bytes) == CUDA_SUCCESS &&
                        cuMemAlloc(&dShifted, bytes) == CUDA_SUCCESS &&
                        cuMemcpyHtoDAsync(dRef, refHost.data(), bytes, stream) == CUDA_SUCCESS &&
                        cuMemcpyHtoDAsync(dShifted, shiftedHost.data(), bytes, stream) ==
                            CUDA_SUCCESS,
                    "CUDA Laminar frame alloc/upload failed");

            require(rt.resourcePool() != nullptr, "Feature18Runtime::resourcePool() must be non-null");
            auto temporalGpu =
                std::make_shared<TemporalGpu>(rt.deviceForPostprocessing(), rt.resourcePool());
            AntiFlickerSettings afSet;
            afSet.mode = AntiFlickerMode::FlowPlus;
            afSet.strength = 0.85f;
            afSet.responseSeconds = 0.08f;

            const UINT64 motionBytes = static_cast<UINT64>(w) * h * 2ULL * sizeof(float);
            ComPtr<ID3D12Resource> motionReadback;
            {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = motionBytes;
                rd.Height = 1;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                require(SUCCEEDED(rt.deviceForPostprocessing()->CreateCommittedResource(
                            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                            IID_PPV_ARGS(&motionReadback))),
                        "Failed to create Laminar motion readback buffer");
            }

            auto makeGpuTemp = [&](bool continuous, bool reuseDelta,
                                   ID3D12Resource* copyMotionTo = nullptr) {
                GpuTemporalInput gt{};
                gt.enabled = true;
                gt.isFlowPlus = true;
                gt.needsMotion = true;
                gt.reuseLastDelta = reuseDelta;
                const float wt = continuous ? std::exp(-1.0f / 24.0f / afSet.responseSeconds) : 0.0f;
                gt.recordCallback = [temporalGpu, w, h, afSet, wt, continuous, copyMotionTo,
                                     motionBytes](
                                        ID3D12GraphicsCommandList* cmd, ID3D12Resource* cur,
                                        ID3D12Resource* guide, ID3D12Resource* mot,
                                        ID3D12Resource* outBuf, ID3D12Fence* f, std::uint64_t fv) {
                    temporalGpu->recordGpu(cmd, w, h, afSet, cur, guide, mot, outBuf, wt,
                                           1.0 / 24.0, !continuous, f, fv);
                    if (copyMotionTo && mot) {
                        D3D12_RESOURCE_BARRIER toCopy{};
                        toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        toCopy.Transition.pResource = mot;
                        toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        toCopy.Transition.StateBefore =
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                        cmd->ResourceBarrier(1, &toCopy);
                        cmd->CopyBufferRegion(copyMotionTo, 0, mot, 0, motionBytes);
                        std::swap(toCopy.Transition.StateBefore, toCopy.Transition.StateAfter);
                        cmd->ResourceBarrier(1, &toCopy);
                    }
                };
                return gt;
            };

            Feature18Settings lamS;
            lamS.inferenceScalePercent = 75;
            lamS.detail.midtone = 1.15f;
            lamS.detail.chromaProtection = 0.4f;

            // Frame 20: Single-pass Laminar DIS++ Balanced (resetHistory=true, refPtr=0 primes curr)
            GpuFrameCacheKey lamKey{};
            lamKey.valid = true;
            lamKey.time = 20.0;
            lamKey.uniqueId = "lam20";
            lamKey.width = w;
            lamKey.height = h;
            lamKey.flowMethod = static_cast<int>(FlowMethod::LaminarDis);
            lamKey.flowQuality = 1;
            lamKey.hasRef = false;
            CudaBridgeNvofRequest lam0{};
            lam0.enabled = true;
            lam0.method = FlowMethod::LaminarDis;
            lam0.laminarQuality = 1;
            lam0.refPtr = 0;
            lam0.hasPrevFrame = false;
            lam0.time = 20.0;
            lam0.frameStep = 1.0;
            auto gt0 = makeGpuTemp(false, false);
            require(bridge.process(rt, stream, dRef, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   true, nullptr, nullptr, nullptr, &lam0, &gt0, &lamKey),
                    bridge.lastError().c_str());
            require(bridge.canReusePrevProxy(21.0, 1.0, w, h, lamS, false, FlowMethod::LaminarDis,
                                             1),
                    "Laminar DIS++ must advertise sequential prevProxy reuse");
            require(!bridge.canReusePrevProxy(21.0, 1.0, w, h, lamS, false,
                                              FlowMethod::LaminarCpmLk, 1),
                    "Switching Laminar DIS++ -> CPM-LK must invalidate prevProxy reuse");
            require(!bridge.canReusePrevProxy(21.0, 1.0, w, h, lamS, false, FlowMethod::LaminarDis,
                                              0),
                    "Changing Laminar quality must invalidate prevProxy reuse");

            // Frame 21: Sequential Laminar DIS++ with refPtr=0 (reuses internal D3D11 history!)
            // Verify non-zero GPU motion matching the horizontal translation!
            lamKey.time = 21.0;
            lamKey.uniqueId = "lam21";
            lamKey.hasRef = true;
            CudaBridgeNvofRequest lam1 = lam0;
            lam1.refPtr = 0;
            lam1.hasPrevFrame = true;
            lam1.time = 21.0;
            auto gt1 = makeGpuTemp(true, false, motionReadback.Get());
            RuntimeTimings lamT1;
            require(bridge.process(rt, stream, dShifted, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   false, nullptr, nullptr, &lamT1, &lam1, &gt1, &lamKey),
                    bridge.lastError().c_str());
            require(!lamT1.passCacheHit && lamT1.passesExecuted == 1,
                    "Sequential Laminar frame 21 must execute Pass 1");
            std::vector<float> f21First(input.size()), f21Repeat(input.size()),
                f21Tweaked(input.size());
            require(cuMemcpyDtoHAsync(f21First.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "Laminar frame 21 readback failed");

            {
                void* mapped = nullptr;
                const D3D12_RANGE readRange{0, static_cast<SIZE_T>(motionBytes)};
                require(SUCCEEDED(motionReadback->Map(0, &readRange, &mapped)) && mapped != nullptr,
                        "Failed to map Laminar motion readback");
                const auto* mv = static_cast<const float*>(mapped);
                double sumVx = 0.0;
                int interiorCount = 0;
                int nonZeroCount = 0;
                for (int y = 40; y < h - 40; ++y) {
                    for (int x = 40; x < w - 40; ++x) {
                        const size_t idx = (static_cast<size_t>(y) * w + x) * 2;
                        const float vx = mv[idx + 0];
                        const float vy = mv[idx + 1];
                        require(std::isfinite(vx) && std::isfinite(vy),
                                "Single-pass Laminar GPU motion non-finite");
                        sumVx += vx;
                        ++interiorCount;
                        if (std::abs(vx) > 1.0f) ++nonZeroCount;
                    }
                }
                const D3D12_RANGE noWrite{0, 0};
                motionReadback->Unmap(0, &noWrite);
                const double meanVx = sumVx / std::max(interiorCount, 1);
                require(nonZeroCount > interiorCount / 2 && meanVx < -2.0,
                        ("Single-pass Laminar DIS++ (refPtr=0) failed to produce valid non-zero "
                         "motion; meanVx=" +
                         std::to_string(meanVx))
                            .c_str());
            }

            // Frame 21 repeated identical render: reuseLastDelta -> bit-exact match + cache hit!
            auto gtRepeat = makeGpuTemp(true, true);
            RuntimeTimings lamTRepeat;
            require(bridge.process(rt, stream, dShifted, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   false, nullptr, nullptr, &lamTRepeat, &lam1, &gtRepeat, &lamKey),
                    bridge.lastError().c_str());
            require(lamTRepeat.passCacheHit && lamTRepeat.passesExecuted == 0,
                    "Repeated frame 21 with GPU AF must hit Pass-Suffix Cache");
            require(cuMemcpyDtoHAsync(f21Repeat.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "Laminar repeat readback failed");
            require(f21Repeat == f21First,
                    "Repeated identical render with GPU AF must be bit-exact (no double EMA)");

            // Frame 21 detail tweak WITH GPU AF active: Pass-Suffix Cache hit (0 NGX calls) + cold AF
            lamS.detail.strength = 0.45f;
            auto gtTweak = makeGpuTemp(false, false);
            RuntimeTimings lamTTweak;
            require(rt.canHitGpuPassCache(lamKey, lamS, false),
                    "GPU Pass-Suffix Cache must hit on detail tweak with AF active");
            require(bridge.process(rt, stream, dShifted, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   false, nullptr, nullptr, &lamTTweak, &lam1, &gtTweak, &lamKey),
                    bridge.lastError().c_str());
            require(lamTTweak.passCacheHit && lamTTweak.passesExecuted == 0,
                    "Detail tweak with GPU AF active must skip NGX passes via cache hit");
            require(cuMemcpyDtoHAsync(f21Tweaked.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "Laminar tweak readback failed");
            for (size_t i = 0; i < f21Tweaked.size(); ++i) {
                if (i % 4 == 3)
                    require(f21Tweaked[i] == shiftedHost[i], "Laminar+AF tweak altered alpha");
                else
                    require(std::isfinite(f21Tweaked[i]), "Laminar+AF tweak nonfinite");
            }

            // Frame 50 -> 51: Single-pass Laminar CPM-LK Balanced (refPtr=0) + Flow+ AF
            lamS.detail.strength = 1.0f;
            lamKey.time = 50.0;
            lamKey.uniqueId = "cpm50";
            lamKey.flowMethod = static_cast<int>(FlowMethod::LaminarCpmLk);
            lamKey.flowQuality = 1;
            lamKey.hasRef = false;
            CudaBridgeNvofRequest cpm0{};
            cpm0.enabled = true;
            cpm0.method = FlowMethod::LaminarCpmLk;
            cpm0.laminarQuality = 1;
            cpm0.refPtr = 0;
            cpm0.hasPrevFrame = false;
            cpm0.time = 50.0;
            cpm0.frameStep = 1.0;
            auto gtCpm0 = makeGpuTemp(false, false);
            require(bridge.process(rt, stream, dRef, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   true, nullptr, nullptr, nullptr, &cpm0, &gtCpm0, &lamKey),
                    bridge.lastError().c_str());

            lamKey.time = 51.0;
            lamKey.uniqueId = "cpm51";
            lamKey.hasRef = true;
            CudaBridgeNvofRequest cpm1 = cpm0;
            cpm1.hasPrevFrame = true;
            cpm1.time = 51.0;
            auto gtCpm1 = makeGpuTemp(true, false);
            require(bridge.process(rt, stream, dShifted, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   false, nullptr, nullptr, nullptr, &cpm1, &gtCpm1, &lamKey),
                    bridge.lastError().c_str());
            require(cuMemcpyDtoHAsync(cudaOut.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "Laminar CPM-LK sequential readback failed");
            for (size_t i = 0; i < cudaOut.size(); ++i) {
                if (i % 4 == 3)
                    require(cudaOut[i] == shiftedHost[i], "Laminar CPM-LK altered alpha");
                else
                    require(std::isfinite(cudaOut[i]), "Laminar CPM-LK output nonfinite");
            }
            cuMemFree(dShifted);
            cuMemFree(dRef);
        }

        // 5b. UI-thread CudaD3D12Bridge destroy regression test (deferred CUDA cleanup drain)
        {
            auto uiBridge = std::make_unique<CudaD3D12Bridge>();
            Feature18Settings uiS;
            uiS.inferenceScalePercent = 75;
            require(uiBridge->process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, uiS, postOpts,
                                      true),
                    uiBridge->lastError().c_str());
            require(cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "UI-thread bridge test stream sync failed");

            bool noCudaContextOnUiThread = false;
            std::thread uiDestroyThread([&] {
                CUcontext curCtx = nullptr;
                noCudaContextOnUiThread =
                    (cuCtxGetCurrent(&curCtx) == CUDA_SUCCESS && curCtx == nullptr);
                uiBridge.reset();
            });
            uiDestroyThread.join();
            require(noCudaContextOnUiThread,
                    "UI-thread destroy test expected no CUDA context bound on worker thread");

            // Create and run a fresh bridge on the CUDA thread to drain g_deferredCudaCleanups
            CudaD3D12Bridge drainBridge;
            require(drainBridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, uiS, postOpts,
                                        true),
                    drainBridge.lastError().c_str());
            std::vector<float> drainOut(input.size());
            require(cuMemcpyDtoHAsync(drainOut.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "Deferred CUDA cleanup drain readback failed");
            for (size_t i = 0; i < drainOut.size(); ++i) {
                if (i % 4 == 3)
                    require(drainOut[i] == input[i], "Drain bridge altered alpha");
                else
                    require(std::isfinite(drainOut[i]), "Drain bridge output nonfinite");
            }
            drainBridge.reset();
        }

        // 5c. Multi-stream alternating CUstream serialization regression test (Resolve lookahead)
        {
            std::array<CUstream, 3> msStreams{};
            std::array<CUdeviceptr, 3> msSrc{};
            std::array<CUdeviceptr, 3> msDst{};
            std::array<std::vector<float>, 3> msHost;
            std::array<std::vector<float>, 3> msGolden;
            for (int k = 0; k < 3; ++k) {
                require(cuStreamCreate(&msStreams[k], CU_STREAM_NON_BLOCKING) == CUDA_SUCCESS,
                        "Multi-stream test cuStreamCreate failed");
                require(cuMemAlloc(&msSrc[k], bytes) == CUDA_SUCCESS &&
                            cuMemAlloc(&msDst[k], bytes) == CUDA_SUCCESS,
                        "Multi-stream test cuMemAlloc failed");
                msHost[k].resize(input.size());
                msGolden[k].resize(input.size());
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        const size_t i = (static_cast<size_t>(y) * w + x) * 4;
                        const float shift = static_cast<float>(k) * 0.22f;
                        msHost[k][i + 0] = std::fmod(0.15f + shift + 0.5f * x / (w - 1), 0.95f);
                        msHost[k][i + 1] = std::fmod(0.20f + shift * 0.7f + 0.5f * y / (h - 1), 0.95f);
                        msHost[k][i + 2] = 0.25f + 0.25f * std::sin((x + k * 23) * 0.08f);
                        msHost[k][i + 3] = 1.0f;
                    }
            }

            Feature18Settings msS;
            msS.modelPreset = ModelPreset::CcSmallFp8;
            msS.useAutoMask = true;
            msS.uiCorrection = true;
            msS.detail.lowFrequency = 1.25f;
            msS.detail.chromaProtection = 0.5f;
            msS.detail.darkProtection = 0.75f;
            msS.detail.highlightProtection = 1.0f;
            AntiFlickerSettings msAf{};
            msAf.mode = AntiFlickerMode::Flow;
            msAf.strength = 1.0f;
            msAf.responseSeconds = 0.08f;

            // Golden single-stream outputs for 3 distinct frames
            CudaD3D12Bridge msBridge;
            auto msTemp = std::make_shared<TemporalGpu>(rt.deviceForPostprocessing(), rt.resourcePool());
            auto makeMsTemp = [&](bool continuous) {
                GpuTemporalInput gt{};
                gt.enabled = true;
                gt.needsMotion = true;
                gt.recordCallback = [msTemp, w, h, msAf, continuous](
                                        ID3D12GraphicsCommandList* cmd, ID3D12Resource* cur,
                                        ID3D12Resource* guide, ID3D12Resource* mot,
                                        ID3D12Resource* out, ID3D12Fence* fence,
                                        std::uint64_t fv) {
                    const float wt = continuous ? std::exp(-1.0f / (60.0f * 0.08f)) : 0.0f;
                    msTemp->recordGpu(cmd, w, h, msAf, cur, guide, mot, out, wt, 1.0 / 60.0,
                                      !continuous, fence, fv);
                };
                return gt;
            };

            for (int k = 0; k < 3; ++k) {
                require(cuMemcpyHtoDAsync(msSrc[k], msHost[k].data(), bytes, msStreams[0]) ==
                            CUDA_SUCCESS,
                        "Multi-stream golden upload failed");
                CudaBridgeNvofRequest req{};
                req.enabled = true;
                req.method = FlowMethod::LaminarDis;
                req.laminarQuality = 1;
                req.hasPrevFrame = (k > 0);
                req.time = 100.0 + k;
                req.frameStep = 1.0;
                auto gt = makeMsTemp(k > 0);
                require(msBridge.process(rt, msStreams[0], msSrc[k], w * 16, msDst[k], w * 16, w, h,
                                         msS, postOpts, k == 0, nullptr, nullptr, nullptr, &req,
                                         &gt, nullptr),
                        msBridge.lastError().c_str());
                require(cuMemcpyDtoHAsync(msGolden[k].data(), msDst[k], bytes, msStreams[0]) ==
                                CUDA_SUCCESS &&
                            cuStreamSynchronize(msStreams[0]) == CUDA_SUCCESS,
                        "Multi-stream golden readback failed");
            }

            // Replay back-to-back across 3 alternating non-blocking streams with ZERO CPU sync!
            msTemp->resetHistory();
            for (int k = 0; k < 3; ++k) {
                require(cuMemcpyHtoDAsync(msSrc[k], msHost[k].data(), bytes, msStreams[k]) ==
                                CUDA_SUCCESS &&
                            cuMemsetD32Async(msDst[k], 0xC479C000u, input.size(), msStreams[k]) ==
                                CUDA_SUCCESS,
                        "Multi-stream async prep failed");
                CudaBridgeNvofRequest req{};
                req.enabled = true;
                req.method = FlowMethod::LaminarDis;
                req.laminarQuality = 1;
                req.hasPrevFrame = (k > 0);
                req.time = 100.0 + k;
                req.frameStep = 1.0;
                auto gt = makeMsTemp(k > 0);
                require(msBridge.process(rt, msStreams[k], msSrc[k], w * 16, msDst[k], w * 16, w, h,
                                         msS, postOpts, k == 0, nullptr, nullptr, nullptr, &req,
                                         &gt, nullptr),
                        msBridge.lastError().c_str());
            }

            std::vector<float> msOut(input.size());
            for (int k = 0; k < 3; ++k) {
                const auto deadline = GetTickCount64() + 5000ULL;
                CUresult qr = CUDA_ERROR_NOT_READY;
                while ((qr = cuStreamQuery(msStreams[k])) == CUDA_ERROR_NOT_READY) {
                    require(GetTickCount64() < deadline,
                            "Multi-stream CUDA fence deadlock (>5s timeout)");
                    Sleep(1);
                }
                require(qr == CUDA_SUCCESS, "Multi-stream cuStreamQuery failed");
                require(cuMemcpyDtoH(msOut.data(), msDst[k], bytes) == CUDA_SUCCESS,
                        "Multi-stream readback failed");
                double maxErr = 0.0;
                for (size_t i = 0; i < msOut.size(); ++i) {
                    require(std::isfinite(msOut[i]), "Multi-stream output nonfinite");
                    if (i % 4 == 3)
                        require(msOut[i] == msHost[k][i], "Multi-stream altered alpha");
                    else
                        maxErr = std::max(maxErr,
                                          std::abs(static_cast<double>(msOut[i]) - msGolden[k][i]));
                }
                require(maxErr < 1e-4,
                        ("Multi-stream output diverged from single-stream golden: " +
                         std::to_string(maxErr))
                            .c_str());
            }

            // 5d. Config-switch (modelPreset & scale) must reuse SharedDeviceSession & GpuResourcePool
            auto* devBefore = rt.deviceForPostprocessing();
            auto poolBefore = rt.resourcePool();
            require(devBefore != nullptr && poolBefore != nullptr,
                    "Expected active device & pool before config switch");
            Feature18Settings cfgS = msS;
            cfgS.modelPreset = ModelPreset::Automatic;
            cfgS.inferenceScalePercent = 75;
            require(msBridge.process(rt, msStreams[0], msSrc[0], w * 16, msDst[0], w * 16, w, h,
                                     cfgS, postOpts, true),
                    msBridge.lastError().c_str());
            require(cuStreamSynchronize(msStreams[0]) == CUDA_SUCCESS,
                    "Config-switch sync failed");
            require(rt.deviceForPostprocessing() == devBefore &&
                        rt.resourcePool().get() == poolBefore.get(),
                    "Config switch tore down SharedDeviceSession/GpuResourcePool unexpectedly");
            cfgS.modelPreset = ModelPreset::CcSmallFp8;
            cfgS.inferenceScalePercent = 100;
            require(msBridge.process(rt, msStreams[1], msSrc[1], w * 16, msDst[1], w * 16, w, h,
                                     cfgS, postOpts, true),
                    msBridge.lastError().c_str());
            require(cuStreamSynchronize(msStreams[1]) == CUDA_SUCCESS,
                    "Config-switch back sync failed");
            require(rt.deviceForPostprocessing() == devBefore &&
                        rt.resourcePool().get() == poolBefore.get(),
                    "Config switch back tore down SharedDeviceSession/GpuResourcePool unexpectedly");

            msBridge.reset();
            msTemp.reset();
            for (int k = 0; k < 3; ++k) {
                cuMemFree(msDst[k]);
                cuMemFree(msSrc[k]);
                cuStreamDestroy(msStreams[k]);
            }
            std::cout << "Multi-stream CUDA serialization & fast config-switch session reuse passed\n";
        }

        // 5e. 9-Instance 4K Multi-Instance LRU Residency Stress Test (2026-12-30 regression)
        {
            bridge.reset();
            rt.releaseIdleResources();

            constexpr int w4k = 3840, h4k = 2160;
            const size_t pixels4k = static_cast<size_t>(w4k) * h4k;
            const size_t floats4k = pixels4k * 4;
            const size_t bytes4k = floats4k * sizeof(float);
            std::vector<float> src4k(floats4k), dst4k(floats4k);
            std::uint32_t rng = 0x13579BDFu;
            for (int y = 0; y < h4k; ++y) {
                const float fy = static_cast<float>(y) / static_cast<float>(h4k - 1);
                for (int x = 0; x < w4k; ++x) {
                    rng ^= rng << 13;
                    rng ^= rng >> 17;
                    rng ^= rng << 5;
                    const float n = ((rng & 1023u) / 1023.0f - 0.5f) * 0.14f;
                    const float fx = static_cast<float>(x) / static_cast<float>(w4k - 1);
                    const size_t idx = (static_cast<size_t>(y) * w4k + x) * 4;
                    src4k[idx + 0] = std::clamp(0.18f + 0.58f * fx + n, 0.02f, 0.98f);
                    src4k[idx + 1] = std::clamp(0.16f + 0.60f * fy - n * 0.8f, 0.02f, 0.98f);
                    src4k[idx + 2] =
                        std::clamp(0.22f + 0.45f * (0.5f * fx + 0.5f * (1.0f - fy)) + n * 0.6f,
                                   0.02f, 0.98f);
                    src4k[idx + 3] = ((x & 3) == 0) ? 0.5f : 1.0f;
                }
            }

            CUdeviceptr dSrc4k = 0, dDst4k = 0;
            require(cuMemAlloc(&dSrc4k, bytes4k) == CUDA_SUCCESS &&
                        cuMemAlloc(&dDst4k, bytes4k) == CUDA_SUCCESS,
                    "4K LRU test cuMemAlloc failed");
            require(cuMemcpyHtoDAsync(dSrc4k, src4k.data(), bytes4k, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "4K LRU test upload failed");

            struct WarmInstance {
                Feature18Runtime rt;
                CudaD3D12Bridge bridge;
                std::shared_ptr<TemporalGpu> temp;
                std::uint64_t lastUsed = 0;
                bool warm = false;
            };
            std::array<WarmInstance, 9> instances;

            Feature18Settings s4k;
            s4k.modelPreset = ModelPreset::CcSmallFp8;
            s4k.inferenceScalePercent = 100;
            s4k.useAutoMask = true;
            s4k.uiCorrection = true;
            s4k.detail.strength = 1.0f;
            s4k.detail.lowFrequency = 1.25f;
            s4k.detail.chromaProtection = 0.5f;
            s4k.detail.darkProtection = 0.75f;
            s4k.detail.highlightProtection = 1.0f;
            s4k.detail.compression = 0.1f;

            AntiFlickerSettings af4k{};
            af4k.mode = AntiFlickerMode::Flow;
            af4k.strength = 1.0f;
            af4k.responseSeconds = 0.08f;

            constexpr int kMaxWarmGpuInstances = 2;
            std::uint64_t lruClock = 0;
            auto evictIdlePeers = [&](int activeIdx) {
                instances[activeIdx].lastUsed = ++lruClock;
                instances[activeIdx].warm = true;
                int warmCount = 0;
                for (const auto& inst : instances)
                    if (inst.warm) ++warmCount;
                while (warmCount > kMaxWarmGpuInstances) {
                    int oldest = -1;
                    std::uint64_t oldestTick = UINT64_MAX;
                    for (int i = 0; i < static_cast<int>(instances.size()); ++i) {
                        if (i == activeIdx || !instances[i].warm) continue;
                        if (instances[i].lastUsed < oldestTick) {
                            oldestTick = instances[i].lastUsed;
                            oldest = i;
                        }
                    }
                    if (oldest < 0) break;
                    instances[oldest].temp.reset();
                    instances[oldest].bridge.reset();
                    instances[oldest].rt.releaseIdleResources();
                    instances[oldest].warm = false;
                    --warmCount;
                }
            };

            ComPtr<IDXGIFactory4> dxgiFactory;
            ComPtr<IDXGIAdapter3> dxgiAdapter;
            auto queryVram = [&](LUID luid, std::uint64_t& curUsage, std::uint64_t& curBudget) {
                if (!dxgiAdapter) {
                    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&dxgiFactory)))) {
                        ComPtr<IDXGIAdapter1> a1;
                        if (SUCCEEDED(dxgiFactory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&a1)))) {
                            a1.As(&dxgiAdapter);
                        }
                    }
                }
                if (dxgiAdapter) {
                    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
                    if (SUCCEEDED(dxgiAdapter->QueryVideoMemoryInfo(
                            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
                        curUsage = info.CurrentUsage;
                        curBudget = info.Budget;
                    }
                }
            };

            constexpr std::array<int, 11> order = {0, 1, 2, 3, 4, 5, 6, 7, 8, 0, 1};
            ID3D12Device* expectedDev = nullptr;
            GpuResourcePool* expectedPoolPtr = nullptr;
            std::uint64_t peakPoolLiveBytes = 0;
            std::uint64_t peakPoolStatBytes = 0;
            std::uint64_t poolBudgetBytes = 0;
            std::uint64_t peakVramBytes = 0;
            std::uint64_t vramBudgetBytes = 0;
            double minMeanAbs = 1e9;

            for (size_t stepIdx = 0; stepIdx < order.size(); ++stepIdx) {
                const int idx = order[stepIdx];
                evictIdlePeers(idx);
                auto& inst = instances[idx];
                require(inst.rt.ensureDevice(), inst.rt.lastError().c_str());
                auto* curDev = inst.rt.deviceForPostprocessing();
                auto curPool = inst.rt.resourcePool();
                require(curDev != nullptr && curPool != nullptr,
                        "4K LRU instance missing shared device or pool");
                if (!expectedDev) {
                    expectedDev = curDev;
                    expectedPoolPtr = curPool.get();
                } else {
                    require(curDev == expectedDev && curPool.get() == expectedPoolPtr,
                            "4K LRU eviction tore down SharedDeviceSession/GpuResourcePool");
                }
                if (!inst.temp) {
                    inst.temp = std::make_shared<TemporalGpu>(curDev, curPool);
                }

                for (int frameIdx = 0; frameIdx < 2; ++frameIdx) {
                    const bool continuous = (frameIdx > 0);
                    CudaBridgeNvofRequest lamReq{};
                    lamReq.enabled = true;
                    lamReq.method = FlowMethod::LaminarDis;
                    lamReq.laminarQuality = 1;
                    lamReq.refPtr = 0;
                    lamReq.hasPrevFrame = continuous;
                    lamReq.time = 200.0 + static_cast<double>(stepIdx) * 10.0 + frameIdx;
                    lamReq.frameStep = 1.0;

                    auto tempPtr = inst.temp;
                    GpuTemporalInput gt{};
                    gt.enabled = true;
                    gt.isFlowPlus = false;
                    gt.needsMotion = true;
                    gt.recordCallback = [tempPtr, w4k, h4k, af4k, continuous](
                                            ID3D12GraphicsCommandList* cmd, ID3D12Resource* cur,
                                            ID3D12Resource* guide, ID3D12Resource* mot,
                                            ID3D12Resource* outBuf, ID3D12Fence* f,
                                            std::uint64_t fv) {
                        const float wt =
                            continuous ? std::exp(-1.0f / (24.0f * af4k.responseSeconds)) : 0.0f;
                        tempPtr->recordGpu(cmd, w4k, h4k, af4k, cur, guide, mot, outBuf, wt,
                                           1.0 / 24.0, !continuous, f, fv);
                    };
                    gt.markSubmittedCallback = [tempPtr](ID3D12Fence* f, std::uint64_t fv) {
                        tempPtr->markSubmitted(f, fv);
                    };

                    require(inst.bridge.process(inst.rt, stream, dSrc4k, w4k * 16, dDst4k, w4k * 16,
                                                w4k, h4k, s4k, postOpts, !continuous, nullptr,
                                                nullptr, nullptr, &lamReq, &gt, nullptr),
                            ("4K LRU step " + std::to_string(stepIdx) + " inst " +
                             std::to_string(idx) + " failed: " + inst.bridge.lastError() + " / " +
                             inst.rt.lastError())
                                .c_str());

                    const auto pStats = curPool->stats();
                    poolBudgetBytes = curPool->budget();
                    peakPoolLiveBytes = std::max(peakPoolLiveBytes, pStats.bytes);
                    peakPoolStatBytes = std::max(peakPoolStatBytes, pStats.peak);
                    require(pStats.bytes < poolBudgetBytes,
                            "4K LRU pool bytes reached/exceeded budget");
                    std::uint64_t curVram = 0, curVramBudget = 0;
                    queryVram(inst.rt.adapterLuid(), curVram, curVramBudget);
                    peakVramBytes = std::max(peakVramBytes, curVram);
                    vramBudgetBytes = std::max(vramBudgetBytes, curVramBudget);
                }

                require(cuMemcpyDtoHAsync(dst4k.data(), dDst4k, bytes4k, stream) == CUDA_SUCCESS &&
                            cuStreamSynchronize(stream) == CUDA_SUCCESS,
                        "4K LRU readback failed");

                double sumAbs = 0.0;
                for (size_t i = 0; i < floats4k; i += 4) {
                    require(dst4k[i + 3] == src4k[i + 3], "4K LRU output altered alpha");
                    for (int c = 0; c < 3; ++c) {
                        const float v = dst4k[i + c];
                        require(std::isfinite(v), "4K LRU output nonfinite");
                        sumAbs += std::abs(static_cast<double>(v) - src4k[i + c]);
                    }
                }
                const double meanAbs = sumAbs / static_cast<double>(pixels4k * 3);
                minMeanAbs = std::min(minMeanAbs, meanAbs);
                require(meanAbs > 1e-4,
                        ("4K LRU instance " + std::to_string(idx) +
                         " produced near-zero neural delta: meanAbs=" + std::to_string(meanAbs))
                            .c_str());
            }

            // Verify pool bytes stayed well below budget (<= 85% of budget)
            require(peakPoolLiveBytes * 100 < poolBudgetBytes * 85,
                    "4K LRU peak live pool bytes exceeded 85% of budget");

            for (auto& inst : instances) {
                inst.temp.reset();
                inst.bridge.reset();
                inst.rt.releaseIdleResources();
            }
            if (expectedPoolPtr) {
                expectedPoolPtr->trimCompleted();
            }
            cuMemFree(dDst4k);
            cuMemFree(dSrc4k);

            constexpr double kMiB = 1024.0 * 1024.0;
            std::cout << std::fixed << std::setprecision(1)
                      << "9-instance 4K LRU residency passed (peakPoolLive="
                      << (peakPoolLiveBytes / kMiB) << " MiB, poolPeak="
                      << (peakPoolStatBytes / kMiB) << " MiB / budget="
                      << (poolBudgetBytes / kMiB) << " MiB, peakVRAM="
                      << (peakVramBytes / kMiB) << " MiB / vramBudget="
                      << (vramBudgetBytes / kMiB) << " MiB, minMeanAbs="
                      << std::setprecision(5) << minMeanAbs << ")\n"
                      << std::defaultfloat;
        }

        // 5f. TemporalGpu CPU->GPU-only Lease Reclamation + GpuResourcePool::trimCompleted() +
        //     prepareGpuProxyPhaseA(..., resetHistory=true) Failure-Latch Recovery
        {
            require(rt.ensureDevice(), rt.lastError().c_str());
            auto* devF = rt.deviceForPostprocessing();
            require(devF != nullptr, "Expected active D3D12 device for 5f");

            // 5f-1 & 5f-2: TemporalGpu CPU->GPU lease reclamation + trimCompleted()
            auto subPool = std::make_shared<GpuResourcePool>(devF, 256ULL * 1024 * 1024);
            auto tgpu = std::make_shared<TemporalGpu>(devF, subPool);

            Feature18Settings sF;
            sF.inferenceScalePercent = 100;
            AntiFlickerSettings afF{};
            afF.mode = AntiFlickerMode::Flow;
            afF.strength = 0.85f;
            afF.responseSeconds = 0.08f;

            std::vector<float> corrF = input;
            for (size_t i = 0; i < corrF.size(); i += 4) {
                corrF[i + 0] = std::clamp(corrF[i + 0] + 0.05f, 0.0f, 1.0f);
            }
            std::vector<float> zeroMotF(static_cast<size_t>(w) * h * 2, 0.0f);
            tgpu->process(w, h, sF, afF, input, corrF, zeroMotF, 0.0f, 1.0 / 24.0);
            const std::uint64_t bytesAfterCpu = subPool->stats().bytes;
            const std::uint64_t cpuOnlyLeaseBytes =
                static_cast<std::uint64_t>(w) * h * (16ULL + 4ULL + 8ULL + 16ULL + 16ULL);
            require(bytesAfterCpu >= cpuOnlyLeaseBytes,
                    "TemporalGpu CPU process did not allocate expected 5 CPU staging/readback leases");

            GpuTemporalInput gtF{};
            gtF.enabled = true;
            gtF.needsMotion = false;
            gtF.recordCallback = [tgpu, w, h, afF](ID3D12GraphicsCommandList* cmd,
                                                   ID3D12Resource* cur, ID3D12Resource* guide,
                                                   ID3D12Resource* mot, ID3D12Resource* outBuf,
                                                   ID3D12Fence* f, std::uint64_t fv) {
                tgpu->recordGpu(cmd, w, h, afF, cur, guide, mot, outBuf, 0.0f, 1.0 / 24.0, true, f,
                                fv);
            };
            gtF.markSubmittedCallback = [tgpu](ID3D12Fence* f, std::uint64_t fv) {
                tgpu->markSubmitted(f, fv);
            };
            require(bridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, sF, postOpts, true,
                                   nullptr, nullptr, nullptr, nullptr, &gtF, nullptr),
                    bridge.lastError().c_str());
            require(cuStreamSynchronize(stream) == CUDA_SUCCESS, "5f GPU temporal sync failed");
            subPool->trimCompleted();
            const auto statsAfterGpuTrim = subPool->stats();
            require(statsAfterGpuTrim.bytes < bytesAfterCpu &&
                        (bytesAfterCpu - statsAfterGpuTrim.bytes) + 65536ULL >= cpuOnlyLeaseBytes,
                    "TemporalGpu CPU->GPU switch failed to release all 5 CPU staging/readback leases");
            require(statsAfterGpuTrim.evictions >= 5,
                    "GpuResourcePool::trimCompleted() did not evict retired CPU leases");

            gtF.recordCallback = nullptr;
            gtF.markSubmittedCallback = nullptr;
            tgpu.reset();
            subPool->trimCompleted();
            require(subPool->stats().bytes == 0,
                    "GpuResourcePool::trimCompleted() failed to reclaim all idle GPU leases");

            // 5f-3: prepareGpuProxyPhaseA(..., resetHistory=true) recovery after failure latch
            Feature18Runtime rtLatch;
            require(rtLatch.ensureDevice(), rtLatch.lastError().c_str());
            auto* latchDev = rtLatch.deviceForPostprocessing();
            auto latchPool = rtLatch.resourcePool();
            require(latchDev != nullptr && latchPool != nullptr,
                    "rtLatch missing shared device or pool");

            auto makeDefaultUavBuf = [&](UINT64 byteSize) {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = byteSize;
                rd.Height = 1;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                ComPtr<ID3D12Resource> res;
                require(SUCCEEDED(latchDev->CreateCommittedResource(
                            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                            IID_PPV_ARGS(&res))),
                        "5f CreateCommittedResource failed");
                return res;
            };
            auto hostInBuf = makeDefaultUavBuf(static_cast<UINT64>(w) * h * 16ULL);
            auto hostOutBuf = makeDefaultUavBuf(static_cast<UINT64>(w) * h * 16ULL);
            auto proxyRgba8Buf = makeDefaultUavBuf(static_cast<UINT64>(w) * h * 4ULL);

            // Trigger an intentional failure inside evaluateGpuShared to set failureLatched=true
            GpuTemporalInput throwingTemp{};
            throwingTemp.enabled = true;
            throwingTemp.recordCallback = [](ID3D12GraphicsCommandList*, ID3D12Resource*,
                                             ID3D12Resource*, ID3D12Resource*, ID3D12Resource*,
                                             ID3D12Fence*, std::uint64_t) {
                throw std::runtime_error("Intentional test failure to latch failureLatched");
            };
            const bool failedAsExpected =
                !rtLatch.processGpuBuffers(hostInBuf.Get(), hostOutBuf.Get(), w, h, sF, true,
                                           postOpts, nullptr, 0, 0, true, nullptr, nullptr, nullptr,
                                           nullptr, &throwingTemp, nullptr, false, nullptr);
            require(failedAsExpected, "Intentional throwing callback did not fail processGpuBuffers");
            require(rtLatch.runtimeStatus().rfind("Error:", 0) == 0,
                    "Expected failureLatched Error status after intentional failure");

            // Without resetHistory=true, Phase A must remain latched
            require(!rtLatch.prepareGpuProxyPhaseA(hostInBuf.Get(), nullptr, proxyRgba8Buf.Get(),
                                                   nullptr, w, h, sF, postOpts, nullptr, 0, 0,
                                                   false),
                    "prepareGpuProxyPhaseA(resetHistory=false) should remain latched");

            // With resetHistory=true, Phase A must recover cleanly AND preserve SharedDeviceSession
            require(rtLatch.prepareGpuProxyPhaseA(hostInBuf.Get(), nullptr, proxyRgba8Buf.Get(),
                                                  nullptr, w, h, sF, postOpts, nullptr, 0, 0, true),
                    ("prepareGpuProxyPhaseA(resetHistory=true) failed to recover: " +
                     rtLatch.lastError())
                        .c_str());
            require(rtLatch.deviceForPostprocessing() == latchDev &&
                        rtLatch.resourcePool().get() == latchPool.get(),
                    "prepareGpuProxyPhaseA recovery unexpectedly tore down SharedDeviceSession");
            require(rtLatch.processGpuBuffers(hostInBuf.Get(), hostOutBuf.Get(), w, h, sF, false,
                                              postOpts, nullptr, 0, 0, true, nullptr, nullptr,
                                              nullptr, nullptr, nullptr, nullptr, true, nullptr),
                    ("Post-recovery processGpuBuffers failed: " + rtLatch.lastError()).c_str());
            rtLatch.releaseIdleResources();

            constexpr double kMiB = 1024.0 * 1024.0;
            std::cout << std::fixed << std::setprecision(2)
                      << "TemporalGpu CPU->GPU lease reclamation (" << (bytesAfterCpu / kMiB)
                      << " -> " << (statsAfterGpuTrim.bytes / kMiB)
                      << " MiB), trimCompleted (0.00 MiB), and prepareGpuProxyPhaseA resetHistory "
                         "recovery passed\n"
                      << std::defaultfloat;
        }

        // 6. HDR Scheme B GPU <-> CPU parity (100% direct composite & 75% scaled Catmull-Rom)
        {
            std::vector<float> pqInput(input.size());
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const size_t i = (static_cast<size_t>(y) * w + x) * 4;
                    pqInput[i + 0] = 0.20f + 0.55f * (static_cast<float>(x) / (w - 1));
                    pqInput[i + 1] = 0.15f + 0.60f * (static_cast<float>(y) / (h - 1));
                    pqInput[i + 2] = 0.25f + 0.40f * std::sin(x * 0.09f) * 0.5f + 0.2f;
                    pqInput[i + 3] = (x % 5 == 0) ? 0.5f : 1.0f;
                }
            Feature18Settings hdrS;
            hdrS.inputEncoding = InputEncoding::Pq;
            hdrS.inferenceScalePercent = 100;
            hdrS.hdrTransferStrength = 0.85f;
            hdrS.detail.strength = 0.9f;
            hdrS.detail.midtone = 1.15f;
            hdrS.detail.chromaProtection = 0.35f;
            hdrS.detail.darkProtection = 0.5f;
            hdrS.detail.highlightProtection = 0.75f;
            hdrS.detail.compression = 0.15f;
            hdrS.detail.lowFrequency = 1.15f;
            hdrS.detail.highFrequency = 0.9f;

            // Remove temporary probe and measure distribution of GPU<->CPU parity on HDR PQ
            std::vector<float> rawProxy(pqInput.size()), gpuOut100(pqInput.size()),
                cpuRef100(pqInput.size()), gpuOut75(pqInput.size());
            Feature18Runtime hdrRt;
            require(hdrRt.process(pqInput.data(), w * 16, rawProxy.data(), w * 16, w, h, hdrS, true,
                                  true),
                    hdrRt.lastError().c_str());
            // Same frame hits Pass-Suffix Cache so GPU composite uses the exact same NGX output!
            require(hdrRt.process(pqInput.data(), w * 16, gpuOut100.data(), w * 16, w, h, hdrS,
                                  false, false),
                    hdrRt.lastError().c_str());
            compositeProxyFrame(pqInput, rawProxy, w, h, hdrS, cpuRef100);
            size_t gt1e4 = 0, gt1e3 = 0, totalCh = 0;
            double sumAbs = 0.0;
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const size_t b = (static_cast<size_t>(y) * w + x) * 4;
                    require(gpuOut100[b + 3] == pqInput[b + 3],
                            "HDR 100% direct composite altered alpha");
                    for (int c = 0; c < 3; ++c) {
                        require(std::isfinite(gpuOut100[b + c]),
                                "HDR 100% direct composite nonfinite");
                        const float d = std::abs(gpuOut100[b + c] - cpuRef100[b + c]);
                        sumAbs += d;
                        ++totalCh;
                        if (d > 1e-4f) ++gt1e4;
                        if (d > 1e-3f) ++gt1e3;
                    }
                }
            const double meanAbs = sumAbs / std::max<size_t>(totalCh, 1);
            // Continuous PQ ramp spans 8-bit x.5 tie-break cliffs between FP32 GPU & FP64 CPU PQ;
            // mean absolute error must stay tiny (< 1e-4) and >99.8% of channels within 1e-3.
            require(meanAbs < 1e-4, "HDR Scheme B 100% GPU<->CPU mean diff too large");
            require(gt1e3 * 500 < totalCh, "HDR Scheme B 100% GPU<->CPU >0.2% channels exceeded 1e-3");

            // Exact-level HDR LinearScRgb 100% GPU<->CPU parity (no FP32/FP64 PQ tie-break):
            // verify tight worst-case max abs diff < 1e-3 across every single pixel!
            Feature18Settings linHdrS = hdrS;
            linHdrS.inputEncoding = InputEncoding::LinearScRgb;
            std::vector<float> linInput(pqInput.size());
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const size_t b = (static_cast<size_t>(y) * w + x) * 4;
                    // Choose decoded integer proxy levels so GPU & CPU quantize identically
                    const int qR = 30 + (x * 180 / w);
                    const int qG = 25 + (y * 190 / h);
                    const int qB = 40 + ((x + y) * 140 / (w + h));
                    const Rgb dec = decodeNeuralProxy({qR / 255.0f, qG / 255.0f, qB / 255.0f}, linHdrS);
                    linInput[b + 0] = dec[0];
                    linInput[b + 1] = dec[1];
                    linInput[b + 2] = dec[2];
                    linInput[b + 3] = 1.0f;
                }
            std::vector<float> linProxy(linInput.size()), linGpu(linInput.size()),
                linCpu(linInput.size());
            require(hdrRt.process(linInput.data(), w * 16, linProxy.data(), w * 16, w, h, linHdrS,
                                  true, true),
                    hdrRt.lastError().c_str());
            require(hdrRt.process(linInput.data(), w * 16, linGpu.data(), w * 16, w, h, linHdrS,
                                  false, false),
                    hdrRt.lastError().c_str());
            compositeProxyFrame(linInput, linProxy, w, h, linHdrS, linCpu);
            float maxLinDiff = 0.0f;
            for (size_t i = 0; i < linInput.size(); ++i) {
                if (i % 4 == 3)
                    require(linGpu[i] == linInput[i], "HDR LinearScRgb alpha altered");
                else {
                    require(std::isfinite(linGpu[i]), "HDR LinearScRgb nonfinite");
                    maxLinDiff = std::max(maxLinDiff, std::abs(linGpu[i] - linCpu[i]));
                }
            }
            require(maxLinDiff < 1e-3f,
                    ("HDR Scheme B 100% LinearScRgb GPU<->CPU max diff exceeded 1e-3: " +
                     std::to_string(maxLinDiff))
                        .c_str());

            // 75% scaled Catmull-Rom anti-ringing HDR PQ path (in-gamut PQ + arbitrary PQ)
            hdrS.inferenceScalePercent = 75;
            std::vector<float> inGamutPq(pqInput.size()), gpuOut75InGamut(pqInput.size());
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const size_t b = (static_cast<size_t>(y) * w + x) * 4;
                    const int qR = 30 + (x * 180 / w);
                    const int qG = 25 + (y * 190 / h);
                    const int qB = 40 + ((x + y) * 140 / (w + h));
                    const Rgb dec = decodeNeuralProxy({qR / 255.0f, qG / 255.0f, qB / 255.0f}, hdrS);
                    inGamutPq[b + 0] = dec[0];
                    inGamutPq[b + 1] = dec[1];
                    inGamutPq[b + 2] = dec[2];
                    inGamutPq[b + 3] = (x % 5 == 0) ? 0.5f : 1.0f;
                }
            require(hdrRt.process(inGamutPq.data(), w * 16, gpuOut75InGamut.data(), w * 16, w, h,
                                  hdrS, true, false),
                    hdrRt.lastError().c_str());
            for (size_t i = 0; i < inGamutPq.size(); ++i) {
                if (i % 4 == 3) {
                    require(gpuOut75InGamut[i] == inGamutPq[i],
                            "HDR 75% scaled in-gamut composite altered alpha");
                } else {
                    require(std::isfinite(gpuOut75InGamut[i]) && gpuOut75InGamut[i] >= 0.0f &&
                                gpuOut75InGamut[i] <= 1.05f,
                            "HDR 75% scaled in-gamut PQ composite out of [0, 1.05]");
                }
            }
            require(hdrRt.process(pqInput.data(), w * 16, gpuOut75.data(), w * 16, w, h, hdrS, true,
                                  false),
                    hdrRt.lastError().c_str());
            for (size_t i = 0; i < pqInput.size(); ++i) {
                if (i % 4 == 3) {
                    require(gpuOut75[i] == pqInput[i], "HDR 75% scaled composite altered alpha");
                } else {
                    require(std::isfinite(gpuOut75[i]) && gpuOut75[i] >= -1.0f &&
                                gpuOut75[i] <= 1.05f,
                            "HDR 75% scaled PQ composite out of signed PQ range [-1, 1.05]");
                }
            }
            std::cout << "HDR Scheme B GPU<->CPU parity passed (PQ 100% mean_abs=" << meanAbs
                      << ", LinearScRgb 100% max_diff=" << maxLinDiff
                      << ", 75% scaled Catmull-Rom valid)\n";
        }

        gpuFlow.reset();
        bridge.reset();
        if (enableD3d12Debug) {
            size_t d3dErrors = 0, d3dWarnings = 0;
            drainInfoQueue(device.Get(), "testDevice", d3dErrors, d3dWarnings);
            drainInfoQueue(rt.deviceForPostprocessing(), "sharedDevice", d3dErrors, d3dWarnings);
            std::cout << "D3D12 Debug Layer summary: errors=" << d3dErrors
                      << ", warnings=" << d3dWarnings << '\n';
            require(d3dErrors == 0, "D3D12 Debug Layer reported CORRUPTION/ERROR messages");
        }
        cuMemFree(dDst);
        cuMemFree(dSrc);
        cuStreamDestroy(stream);
        cuCtxDestroy(cuCtx);
        std::cout << "CUDA-D3D12 bridge + Laminar + AF Cache + HDR Scheme B contracts passed (DLL="
                  << rt.snippetVersion() << ")\n";
    }

    std::cout << "Real NGX 1/2/3-pass SDR/HDR + instance lifetime + padded readback + fence pool "
                 "contracts passed; "
                 "stride_error="
              << maximum << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
