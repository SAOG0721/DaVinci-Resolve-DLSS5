// SPDX-License-Identifier: GPL-3.0-only
#include <cuda.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "ColorPipeline.h"
#include "CudaD3D12Bridge.h"
#include "Feature18Runtime.h"
#include "OpticalFlow.h"

using namespace resolve_dlss5;
using Clock = std::chrono::steady_clock;

template <class F>
double measure(F&& operation) {
    const auto start = Clock::now();
    operation();
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::uint64_t fingerprint(const std::vector<float>& pixels) {
    std::uint64_t value = 14695981039346656037ULL;
    for (auto *p = reinterpret_cast<const unsigned char*>(pixels.data()),
              *end = p + pixels.size() * sizeof(float);
         p != end; ++p)
        value = (value ^ *p) * 1099511628211ULL;
    return value;
}

int main(int argc, char** argv) try {
    const int width = argc > 1 ? std::stoi(argv[1]) : 1920;
    const int height = argc > 2 ? std::stoi(argv[2]) : 1080;
    const bool gpu = argc > 3 && std::string(argv[3]) == "--gpu";
    if (width <= 0 || height <= 0 || width > 4096 || height > 4096)
        throw std::runtime_error("Probe extent must fit 4096x4096");
    const std::size_t count = static_cast<std::size_t>(width) * height;
    std::vector<float> original(count * 4), neural(count * 4), output;
    for (std::size_t i = 0; i < count; ++i) {
        const float x = static_cast<float>(i % width) / width;
        const float y = static_cast<float>(i / width) / height;
        original[i * 4] = x;
        original[i * 4 + 1] = y;
        original[i * 4 + 2] = .25f + .1f * std::sin(x * 120);
        original[i * 4 + 3] = 1;
        for (int c = 0; c < 3; ++c)
            neural[i * 4 + c] = std::clamp(original[i * 4 + c] * .99f + .006f, 0.f, 1.f);
        neural[i * 4 + 3] = 1;
    }

    auto print = [&](const char* name, double ms, std::uint64_t hash = 0) {
        std::cout << "{\"stage\":\"" << name << "\",\"width\":" << width << ",\"height\":" << height
                  << ",\"ms\":" << ms << ",\"fingerprint\":\"" << hash << "\"}\n"
                  << std::flush;
    };

    Feature18Settings settings;
    settings.inputEncoding = InputEncoding::SdrSrgb;

    for (int mode = 0; mode < 3; ++mode) {
        auto s = settings;
        if (mode > 0) {
            s.detail.hueProtection = .3f;
            s.detail.darkProtection = .1f;
            s.detail.compression = .5f;
        }
        if (mode == 2) {
            s.detail.lowFrequency = .8f;
            s.detail.highFrequency = 1.2f;
        }
        double sum = 0;
        for (int iteration = 0; iteration < 3; ++iteration) {
            const auto elapsed =
                measure([&] { compositeProxyFrame(original, neural, width, height, s, output); });
            if (iteration > 0) sum += elapsed;
        }
        print(mode == 0 ? "cpu-default" : mode == 1 ? "cpu-protection" : "cpu-frequency", sum / 2,
              fingerprint(output));
    }

    if (gpu) {
        Feature18Runtime runtime;
        output.resize(original.size());
        auto freqSettings = settings;
        freqSettings.detail.hueProtection = .3f;
        freqSettings.detail.darkProtection = .1f;
        freqSettings.detail.compression = .5f;
        freqSettings.detail.lowFrequency = .8f;
        freqSettings.detail.highFrequency = 1.2f;

        // 1. CPU-host -> GPU full pipeline (NR + frequency + protection + composite on GPU!)
        for (int scale : {100, 75, 50}) {
            auto s = freqSettings;
            s.inferenceScalePercent = scale;
            double warmSum = 0;
            for (int iter = 0; iter < 4; ++iter) {
                RuntimeTimings t;
                // Slightly perturb 1 pixel to force real NR evaluation (not pass-cache)
                original[0] = 0.1f + 0.01f * iter;
                const double elapsed = measure([&] {
                    if (!runtime.process(original.data(), width * 16, output.data(), width * 16,
                                         width, height, s, iter == 0, false, nullptr, &t))
                        throw std::runtime_error(runtime.lastError());
                });
                if (iter > 0) warmSum += elapsed;
            }
            const std::string label = "gpu-full-freq-" + std::to_string(scale) + "pct";
            print(label.c_str(), warmSum / 3.0);
        }

        // 2. Pass-Suffix Cache hit (detail/protection change on same frame -> 0 NGX calls)
        {
            auto s = freqSettings;
            s.inferenceScalePercent = 100;
            runtime.process(original.data(), width * 16, output.data(), width * 16, width, height,
                            s, true);
            double cacheSum = 0;
            for (int iter = 0; iter < 4; ++iter) {
                s.detail.strength = 0.8f + 0.05f * iter;
                RuntimeTimings t;
                const double elapsed = measure([&] {
                    if (!runtime.process(original.data(), width * 16, output.data(), width * 16,
                                         width, height, s, false, false, nullptr, &t))
                        throw std::runtime_error(runtime.lastError());
                });
                if (iter > 0) cacheSum += elapsed;
            }
            print("gpu-pass-cache-hit-freq", cacheSum / 3.0);
        }

        // 3. CUDA <-> D3D12 Zero-Copy GPU Bridge (100% & 75% with full frequency+protection!)
        if (cuInit(0) == CUDA_SUCCESS) {
            CUdevice cuDev = 0;
            CUcontext cuCtx = nullptr;
            CUstream stream = nullptr;
            if (cuDeviceGet(&cuDev, 0) == CUDA_SUCCESS &&
                cuCtxCreate(&cuCtx, 0, cuDev) == CUDA_SUCCESS &&
                cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING) == CUDA_SUCCESS) {
                const size_t bytes = original.size() * sizeof(float);
                CUdeviceptr dSrc = 0, dRef = 0, dDst = 0;
                cuMemAlloc(&dSrc, bytes);
                cuMemAlloc(&dRef, bytes);
                cuMemAlloc(&dDst, bytes);
                cuMemcpyHtoD(dSrc, original.data(), bytes);
                cuMemcpyHtoD(dRef, neural.data(), bytes);
                CudaD3D12Bridge bridge;
                OpticalFlow opticalFlow;
                NeuralPostOptions opts;
                for (int scale : {100, 75, 50}) {
                    auto s = freqSettings;
                    s.inferenceScalePercent = scale;
                    double warmSum = 0;
                    for (int iter = 0; iter < 5; ++iter) {
                        const double elapsed = measure([&] {
                            if (!bridge.process(runtime, stream, dSrc, width * 16, dDst, width * 16,
                                                width, height, s, opts, iter == 0))
                                throw std::runtime_error(bridge.lastError());
                            cuStreamSynchronize(stream);
                        });
                        if (iter > 1) warmSum += elapsed;
                    }
                    const std::string label = "cuda-d3d12-freq-" + std::to_string(scale) + "pct";
                    print(label.c_str(), warmSum / 3.0);
                }

                // 4. Full Zero-Copy GPU CUDA-D3D12 + NVOF (Balanced 4/MEDIUM) + DLSSNR sequential
                for (int scale : {100, 75}) {
                    auto s = freqSettings;
                    s.inferenceScalePercent = scale;
                    double warmSum = 0;
                    for (int iter = 0; iter < 6; ++iter) {
                        CudaBridgeNvofRequest nvofReq{};
                        nvofReq.enabled = true;
                        nvofReq.opticalFlow = &opticalFlow;
                        nvofReq.quality = 2;  // Balanced (4/MEDIUM, Magpie 0.6.14 default)
                        nvofReq.refPtr = (iter == 1) ? dRef : 0;
                        nvofReq.refRowBytes = width * 16;
                        nvofReq.hasPrevFrame = (iter > 0);
                        nvofReq.time = static_cast<double>(iter);
                        nvofReq.frameStep = 1.0;
                        const double elapsed = measure([&] {
                            if (!bridge.process(runtime, stream, (iter & 1) ? dSrc : dRef,
                                                width * 16, dDst, width * 16, width, height, s,
                                                opts, iter == 0, nullptr, nullptr, nullptr,
                                                &nvofReq))
                                throw std::runtime_error(bridge.lastError());
                            cuStreamSynchronize(stream);
                        });
                        if (iter >= 3) warmSum += elapsed;
                    }
                    const std::string label = "cuda-d3d12-nvof-balanced-" + std::to_string(scale) + "pct";
                    print(label.c_str(), warmSum / 3.0);
                }

                // 4b. Full Zero-Copy GPU CUDA-D3D12 + Project Laminar v0.5.0 + DLSSNR sequential
                struct LaminarBench {
                    const char* label;
                    FlowMethod method;
                    int quality;
                    int scale;
                };
                const LaminarBench laminarBenches[] = {
                    {"cuda-d3d12-laminar-dis-fast-75pct", FlowMethod::LaminarDis, 0, 75},
                    {"cuda-d3d12-laminar-dis-bal-75pct", FlowMethod::LaminarDis, 1, 75},
                    {"cuda-d3d12-laminar-dis-qual-75pct", FlowMethod::LaminarDis, 2, 75},
                    {"cuda-d3d12-laminar-dis-qual-100pct", FlowMethod::LaminarDis, 2, 100},
                    {"cuda-d3d12-laminar-cpmlk-qual-75pct", FlowMethod::LaminarCpmLk, 2, 75},
                };
                for (const auto& lb : laminarBenches) {
                    auto s = freqSettings;
                    s.inferenceScalePercent = lb.scale;
                    double warmSum = 0;
                    for (int iter = 0; iter < 6; ++iter) {
                        CudaBridgeNvofRequest lamReq{};
                        lamReq.enabled = true;
                        lamReq.method = lb.method;
                        lamReq.laminarQuality = lb.quality;
                        lamReq.refPtr = (iter == 1) ? dRef : 0;
                        lamReq.refRowBytes = width * 16;
                        lamReq.hasPrevFrame = (iter > 0);
                        lamReq.time = static_cast<double>(iter);
                        lamReq.frameStep = 1.0;
                        const double elapsed = measure([&] {
                            if (!bridge.process(runtime, stream, (iter & 1) ? dSrc : dRef,
                                                width * 16, dDst, width * 16, width, height, s,
                                                opts, iter == 0, nullptr, nullptr, nullptr,
                                                &lamReq))
                                throw std::runtime_error(bridge.lastError());
                            cuStreamSynchronize(stream);
                        });
                        if (iter >= 3) warmSum += elapsed;
                    }
                    print(lb.label, warmSum / 3.0);
                }

                // 4c. CUDA-D3D12 HDR Scheme B (Rec.2020 PQ, 75% scale)
                {
                    auto s = freqSettings;
                    s.inputEncoding = InputEncoding::Pq;
                    s.inferenceScalePercent = 75;
                    double warmSum = 0;
                    for (int iter = 0; iter < 5; ++iter) {
                        const double elapsed = measure([&] {
                            if (!bridge.process(runtime, stream, dSrc, width * 16, dDst, width * 16,
                                                width, height, s, opts, iter == 0))
                                throw std::runtime_error(bridge.lastError());
                            cuStreamSynchronize(stream);
                        });
                        if (iter > 1) warmSum += elapsed;
                    }
                    print("cuda-d3d12-hdr-pq-75pct", warmSum / 3.0);
                }

                // 5. Paused same-frame GPU Pass-Suffix Cache hit (Strength tweak on CUDA-D3D12)
                {
                    auto s = freqSettings;
                    s.inferenceScalePercent = 75;
                    GpuFrameCacheKey key{};
                    key.valid = true;
                    key.time = 100.0;
                    key.uniqueId = "frame100";
                    key.width = width;
                    key.height = height;
                    key.flowMethod = 2;
                    key.flowQuality = 2;
                    key.hasRef = true;
                    bridge.process(runtime, stream, dSrc, width * 16, dDst, width * 16, width,
                                   height, s, opts, true, nullptr, nullptr, nullptr, nullptr,
                                   nullptr, &key);
                    cuStreamSynchronize(stream);
                    double cacheSum = 0;
                    for (int iter = 0; iter < 5; ++iter) {
                        s.detail.strength = 0.7f + 0.05f * iter;
                        RuntimeTimings t;
                        const double elapsed = measure([&] {
                            if (!bridge.process(runtime, stream, dSrc, width * 16, dDst, width * 16,
                                                width, height, s, opts, false, nullptr, nullptr, &t,
                                                nullptr, nullptr, &key))
                                throw std::runtime_error(bridge.lastError());
                            cuStreamSynchronize(stream);
                        });
                        if (iter > 1) cacheSum += elapsed;
                    }
                    print("cuda-d3d12-pass-cache-hit-75pct", cacheSum / 3.0);
                }

                opticalFlow.reset();
                bridge.reset();
                cuMemFree(dDst);
                cuMemFree(dRef);
                cuMemFree(dSrc);
                cuStreamDestroy(stream);
                cuCtxDestroy(cuCtx);
            }
        }
    }
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
