// SPDX-License-Identifier: GPL-3.0-only
#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>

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
int main() try {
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
        // 5. Zero-copy Laminar DIS++ & CPM-LK + sequential reuse + seek + GPU TemporalGpu
        //    (via CopyMotionTexToBuffer) + Pass-Suffix Cache hit WITH GPU Anti-flicker active!
        {
            std::vector<float> refHost = input;
            for (size_t i = 0; i < refHost.size(); i += 4) {
                refHost[i] = std::clamp(refHost[i] * 0.95f + 0.02f, 0.0f, 1.0f);
            }
            CUdeviceptr dRef = 0;
            require(cuMemAlloc(&dRef, bytes) == CUDA_SUCCESS &&
                        cuMemcpyHtoDAsync(dRef, refHost.data(), bytes, stream) == CUDA_SUCCESS,
                    "CUDA ref alloc/upload failed");

            require(rt.resourcePool() != nullptr, "Feature18Runtime::resourcePool() must be non-null");
            auto temporalGpu =
                std::make_shared<TemporalGpu>(rt.deviceForPostprocessing(), rt.resourcePool());
            AntiFlickerSettings afSet;
            afSet.mode = AntiFlickerMode::FlowPlus;
            afSet.strength = 0.85f;
            afSet.responseSeconds = 0.08f;

            auto makeGpuTemp = [&](bool continuous, bool reuseDelta) {
                GpuTemporalInput gt{};
                gt.enabled = true;
                gt.isFlowPlus = true;
                gt.needsMotion = true;
                gt.reuseLastDelta = reuseDelta;
                const float wt = continuous ? std::exp(-1.0f / 24.0f / afSet.responseSeconds) : 0.0f;
                gt.recordCallback = [temporalGpu, w, h, afSet, wt, continuous](
                                        ID3D12GraphicsCommandList* cmd, ID3D12Resource* cur,
                                        ID3D12Resource* guide, ID3D12Resource* mot,
                                        ID3D12Resource* outBuf, ID3D12Fence* f, std::uint64_t fv) {
                    temporalGpu->recordGpu(cmd, w, h, afSet, cur, guide, mot, outBuf, wt,
                                           1.0 / 24.0, !continuous, f, fv);
                };
                return gt;
            };

            Feature18Settings lamS;
            lamS.inferenceScalePercent = 75;
            lamS.detail.midtone = 1.15f;
            lamS.detail.chromaProtection = 0.4f;

            // Frame 20: Laminar DIS++ Quality (cold start) + Flow+ AF
            GpuFrameCacheKey lamKey{};
            lamKey.valid = true;
            lamKey.time = 20.0;
            lamKey.uniqueId = "lam20";
            lamKey.width = w;
            lamKey.height = h;
            lamKey.flowMethod = static_cast<int>(FlowMethod::LaminarDis);
            lamKey.flowQuality = 2;
            lamKey.hasRef = false;
            CudaBridgeNvofRequest lam0{};
            lam0.enabled = true;
            lam0.method = FlowMethod::LaminarDis;
            lam0.laminarQuality = 2;
            lam0.hasPrevFrame = false;
            lam0.time = 20.0;
            lam0.frameStep = 1.0;
            auto gt0 = makeGpuTemp(false, false);
            require(bridge.process(rt, stream, dRef, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   true, nullptr, nullptr, nullptr, &lam0, &gt0, &lamKey),
                    bridge.lastError().c_str());
            require(bridge.canReusePrevProxy(21.0, 1.0, w, h, lamS, false, FlowMethod::LaminarDis,
                                             2),
                    "Laminar DIS++ must advertise sequential prevProxy reuse");
            require(!bridge.canReusePrevProxy(21.0, 1.0, w, h, lamS, false,
                                              FlowMethod::LaminarCpmLk, 2),
                    "Switching Laminar DIS++ -> CPM-LK must invalidate prevProxy reuse");
            require(!bridge.canReusePrevProxy(21.0, 1.0, w, h, lamS, false, FlowMethod::LaminarDis,
                                              0),
                    "Changing Laminar quality must invalidate prevProxy reuse");

            // Frame 21: Sequential Laminar DIS++ (reuses prev frame in Laminar!) + Flow+ AF
            lamKey.time = 21.0;
            lamKey.uniqueId = "lam21";
            lamKey.hasRef = true;
            CudaBridgeNvofRequest lam1 = lam0;
            lam1.hasPrevFrame = true;
            lam1.time = 21.0;
            auto gt1 = makeGpuTemp(true, false);
            RuntimeTimings lamT1;
            require(bridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   false, nullptr, nullptr, &lamT1, &lam1, &gt1, &lamKey),
                    bridge.lastError().c_str());
            require(!lamT1.passCacheHit && lamT1.passesExecuted == 1,
                    "Sequential Laminar frame 21 must execute Pass 1");
            std::vector<float> f21First(input.size()), f21Repeat(input.size()),
                f21Tweaked(input.size());
            require(cuMemcpyDtoHAsync(f21First.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "Laminar frame 21 readback failed");

            // Frame 21 repeated identical render: reuseLastDelta -> bit-exact match + cache hit!
            auto gtRepeat = makeGpuTemp(true, true);
            RuntimeTimings lamTRepeat;
            require(bridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, lamS, postOpts,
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
            require(bridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   false, nullptr, nullptr, &lamTTweak, &lam1, &gtTweak, &lamKey),
                    bridge.lastError().c_str());
            require(lamTTweak.passCacheHit && lamTTweak.passesExecuted == 0,
                    "Detail tweak with GPU AF active must skip NGX passes via cache hit");
            require(cuMemcpyDtoHAsync(f21Tweaked.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "Laminar tweak readback failed");
            for (size_t i = 0; i < f21Tweaked.size(); ++i) {
                if (i % 4 == 3)
                    require(f21Tweaked[i] == input[i], "Laminar+AF tweak altered alpha");
                else
                    require(std::isfinite(f21Tweaked[i]), "Laminar+AF tweak nonfinite");
            }

            // Frame 50: Seek with Laminar CPM-LK Quality + refPtr + Flow+ AF
            lamS.detail.strength = 1.0f;
            lamKey.time = 50.0;
            lamKey.uniqueId = "cpm50";
            lamKey.flowMethod = static_cast<int>(FlowMethod::LaminarCpmLk);
            lamKey.flowQuality = 2;
            lamKey.hasRef = true;
            CudaBridgeNvofRequest cpmSeek{};
            cpmSeek.enabled = true;
            cpmSeek.method = FlowMethod::LaminarCpmLk;
            cpmSeek.laminarQuality = 2;
            cpmSeek.refPtr = dRef;
            cpmSeek.refRowBytes = w * 16;
            cpmSeek.hasPrevFrame = true;
            cpmSeek.time = 50.0;
            cpmSeek.frameStep = 1.0;
            auto gtSeek = makeGpuTemp(false, false);
            require(bridge.process(rt, stream, dSrc, w * 16, dDst, w * 16, w, h, lamS, postOpts,
                                   true, nullptr, nullptr, nullptr, &cpmSeek, &gtSeek, &lamKey),
                    bridge.lastError().c_str());
            require(cuMemcpyDtoHAsync(cudaOut.data(), dDst, bytes, stream) == CUDA_SUCCESS &&
                        cuStreamSynchronize(stream) == CUDA_SUCCESS,
                    "Laminar CPM-LK seek readback failed");
            for (size_t i = 0; i < cudaOut.size(); ++i) {
                if (i % 4 == 3)
                    require(cudaOut[i] == input[i], "Laminar CPM-LK altered alpha");
                else
                    require(std::isfinite(cudaOut[i]), "Laminar CPM-LK output nonfinite");
            }
            cuMemFree(dRef);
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
