// SPDX-License-Identifier: GPL-3.0-only
#include <algorithm>
#include <cmath>
#include <iostream>
#include <stdexcept>

#include <cuda.h>

#include "ColorPipeline.h"
#include "CudaD3D12Bridge.h"
#include "Feature18Runtime.h"
#include "OpticalFlow.h"
#include "GpuResourcePool.h"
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
        gpuFlow.reset();
        bridge.reset();
        cuMemFree(dDst);
        cuMemFree(dSrc);
        cuStreamDestroy(stream);
        cuCtxDestroy(cuCtx);
        std::cout << "CUDA-D3D12 bridge + Pass-Suffix Cache + Scale + ModelPreset contracts passed (DLL="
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
