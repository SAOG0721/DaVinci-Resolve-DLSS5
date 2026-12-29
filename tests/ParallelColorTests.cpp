// SPDX-License-Identifier: GPL-3.0-only
#include <algorithm>
#include <cmath>
#include <cstring>
#include <future>
#include <limits>
#include <stdexcept>

#include "ColorPipeline.h"
#include "ParallelRows.h"

using namespace resolve_dlss5;
namespace {
void equal(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size() || std::memcmp(a.data(), b.data(), a.size() * sizeof(float)))
        throw std::runtime_error("Parallel/neutral composite changed pixel bits");
}
void closeVec(const std::vector<float>& a, const std::vector<float>& b, float tol) {
    if (a.size() != b.size()) throw std::runtime_error("Composite vector size mismatch");
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (i % 4 == 3) {
            if (std::memcmp(&a[i], &b[i], sizeof(float)) != 0)
                throw std::runtime_error("HDR composite altered alpha bits");
        } else if (!std::isfinite(a[i]) || !std::isfinite(b[i]) || std::abs(a[i] - b[i]) > tol) {
            throw std::runtime_error("HDR Scheme B composite diverged from serial linear backfill");
        }
    }
}
float finiteRef(float x) noexcept { return std::isfinite(x) ? x : 0.0f; }
float decodeSrgbRef(float v) noexcept {
    v = std::clamp(v, 0.0f, 1.0f);
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
}
Rgb to709Ref(Rgb x) noexcept {
    return {1.660491f * x[0] - .587641f * x[1] - .072850f * x[2],
            -.124550f * x[0] + 1.132900f * x[1] - .008349f * x[2],
            -.018151f * x[0] - .100579f * x[1] + 1.118730f * x[2]};
}
Rgb to2020Ref(Rgb x) noexcept {
    return {.627404f * x[0] + .329283f * x[1] + .043313f * x[2],
            .069097f * x[0] + .919540f * x[1] + .011362f * x[2],
            .016391f * x[0] + .088013f * x[1] + .895595f * x[2]};
}
float pqToNitsRef(float x) noexcept {
    constexpr double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 32.0;
    constexpr double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 128.0, c3 = 2392.0 / 128.0;
    double v = std::pow(std::min<double>(std::abs(x), 1.0), 1.0 / m2);
    return std::copysign(
        static_cast<float>(
            10000.0 * std::pow(std::max(v - c1, 0.0) / std::max(c2 - c3 * v, 1e-12), 1.0 / m1)),
        x);
}
float nitsToPqRef(float x) noexcept {
    constexpr double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 32.0;
    constexpr double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 128.0, c3 = 2392.0 / 128.0;
    double v = std::pow(std::abs(x) / 10000.0, m1);
    return std::copysign(static_cast<float>(std::pow((c1 + c2 * v) / (1.0 + c3 * v), m2)), x);
}
float hlgInvRef(float x) noexcept {
    constexpr float a = .17883277f, b = .28466892f, c = .55991073f;
    float v = std::abs(x);
    return std::copysign(v <= .5f ? v * v / 3.0f : (std::exp((v - c) / a) + b) / 12.0f, x);
}
float hlgFwdRef(float x) noexcept {
    constexpr float a = .17883277f, b = .28466892f, c = .55991073f;
    float v = std::abs(x);
    return std::copysign(v <= 1.0f / 12.0f ? std::sqrt(3.0f * v) : a * std::log(12.0f * v - b) + c,
                         x);
}
}  // namespace
void verifyParallelColor() {
    constexpr int w = 256, h = 256;
    constexpr size_t count = w * h;
    std::vector<float> original(count * 4), neural(count * 4);
    for (size_t i = 0; i < count; ++i) {
        const float alpha = i % 7 == 0 ? 0 : i % 3 == 0 ? .25f : 1;
        for (int c = 0; c < 3; ++c) {
            original[i * 4 + c] =
                (static_cast<float>((i * (c + 3)) % 257) / 256 * 1.4f - .2f) * alpha;
            neural[i * 4 + c] = static_cast<float>((i * (c + 5)) % 257) / 256;
        }
        original[i * 4 + 3] = alpha;
        neural[i * 4 + 3] = 1;
    }
    original[4] = std::numeric_limits<float>::quiet_NaN();
    original[9] = std::numeric_limits<float>::infinity();
    original[15] = std::numeric_limits<float>::quiet_NaN();
    for (auto encoding :
         {InputEncoding::SdrSrgb, InputEncoding::SdrRec709, InputEncoding::Pq, InputEncoding::Hlg,
          InputEncoding::LinearScRgb, InputEncoding::LinearRec2020}) {
        Feature18Settings s;
        s.inputEncoding = encoding;
        s.premultiplied = true;
        s.hdrTransferStrength = .7f;
        std::vector<float> parallel, serial;
        compositeProxyFrame(original, neural, w, h, s, parallel);
        // Parallel vs serial bit-exactness on neutral path
        row_detail::active = true;
        compositeProxyFrame(original, neural, w, h, s, serial);
        row_detail::active = false;
        equal(parallel, serial);

        // Independent per-pixel reference check:
        // - SDR & LinearScRgb remain bit-exact against netHostCorrection
        // - PQ / HLG / LinearRec2020 verify HDR Scheme B linear backfill
        const bool isLinearBackfillHdr =
            (encoding == InputEncoding::Pq || encoding == InputEncoding::Hlg ||
             encoding == InputEncoding::LinearRec2020);
        const HdrProxyParams hp = computeHdrProxyParams(s);
        const float invPw = 1.0f / std::max(s.paperWhiteScale, 1e-6f);
        const float hdrStr = std::clamp(s.hdrTransferStrength, 0.0f, 1.0f);
        serial = original;
        for (size_t i = 0; i < count; ++i) {
            const float a = original[i * 4 + 3];
            const float gain = std::isfinite(a) && a > 1e-6f ? a : 0.0f;
            Rgb rgb{original[i * 4], original[i * 4 + 1], original[i * 4 + 2]};
            for (float& v : rgb) v = gain > 0.0f ? v / a : 0.0f;
            const auto baseQ = quantizeNeuralProxy(encodeNeuralProxy(rgb, s));
            const auto nrQ =
                quantizeNeuralProxy({neural[i * 4], neural[i * 4 + 1], neural[i * 4 + 2]});
            if (!isLinearBackfillHdr) {
                const auto base = unpackProxy(baseQ);
                const auto nr = unpackProxy(nrQ);
                const auto delta = netHostCorrection(base, controlProxy(base, nr, s.detail), s);
                for (int c = 0; c < 3; ++c) {
                    const float correction = delta[c] * gain;
                    serial[i * 4 + c] = std::isfinite(original[i * 4 + c])
                                            ? (correction == 0 ? original[i * 4 + c]
                                                               : original[i * 4 + c] + correction)
                                            : 0.0f;
                }
            } else {
                if (baseQ == nrQ || gain == 0.0f) {
                    for (int c = 0; c < 3; ++c)
                        serial[i * 4 + c] = std::isfinite(original[i * 4 + c]) ? original[i * 4 + c]
                                                                               : 0.0f;
                } else {
                    const auto base = unpackProxy(baseQ);
                    const auto nr = unpackProxy(nrQ);
                    Rgb dWork{};
                    for (int c = 0; c < 3; ++c) {
                        const float oLin = std::clamp(
                            hp.shoulder * (std::exp(decodeSrgbRef(base[c]) * hp.logPeakDenom) - 1.0f),
                            0.0f, hp.peakScale);
                        const float nLin = std::clamp(
                            hp.shoulder * (std::exp(decodeSrgbRef(nr[c]) * hp.logPeakDenom) - 1.0f),
                            0.0f, hp.peakScale);
                        dWork[c] = (nLin - oLin) * invPw * hdrStr;
                    }
                    Rgb corr{};
                    if (encoding == InputEncoding::LinearRec2020) {
                        const Rgb d2020 = to2020Ref(dWork);
                        corr = {d2020[0] * gain, d2020[1] * gain, d2020[2] * gain};
                    } else if (encoding == InputEncoding::Pq) {
                        Rgb lin2020{pqToNitsRef(finiteRef(rgb[0])) / s.referenceWhiteNits,
                                    pqToNitsRef(finiteRef(rgb[1])) / s.referenceWhiteNits,
                                    pqToNitsRef(finiteRef(rgb[2])) / s.referenceWhiteNits};
                        Rgb w709 = to709Ref(lin2020);
                        Rgb u2020 = to2020Ref({w709[0] + dWork[0], w709[1] + dWork[1],
                                               w709[2] + dWork[2]});
                        for (int c = 0; c < 3; ++c) {
                            const float enc = finiteRef(nitsToPqRef(u2020[c] * s.referenceWhiteNits));
                            corr[c] = (enc - finiteRef(rgb[c])) * gain;
                        }
                    } else {  // HLG
                        const float gamma = 1.2f + .42f * std::log10(s.peakNits / 1000.0f);
                        Rgb s2020{hlgInvRef(finiteRef(rgb[0])), hlgInvRef(finiteRef(rgb[1])),
                                  hlgInvRef(finiteRef(rgb[2]))};
                        const float lum =
                            std::max(std::abs(.2627f * s2020[0] + .6780f * s2020[1] + .0593f * s2020[2]),
                                     1e-8f);
                        const float gIn = std::pow(lum, gamma - 1.0f) * s.peakNits / s.referenceWhiteNits;
                        Rgb w709 = to709Ref({s2020[0] * gIn, s2020[1] * gIn, s2020[2] * gIn});
                        Rgb u2020 = to2020Ref({w709[0] + dWork[0], w709[1] + dWork[1],
                                               w709[2] + dWork[2]});
                        const float dLum = std::max(
                            std::abs(.2627f * u2020[0] + .6780f * u2020[1] + .0593f * u2020[2]) *
                                s.referenceWhiteNits / s.peakNits,
                            1e-8f);
                        const float scLum = std::pow(dLum, 1.0f / gamma);
                        const float gOut =
                            s.referenceWhiteNits / s.peakNits * std::pow(scLum, 1.0f - gamma);
                        for (int c = 0; c < 3; ++c) {
                            const float enc = finiteRef(hlgFwdRef(u2020[c] * gOut));
                            corr[c] = (enc - finiteRef(rgb[c])) * gain;
                        }
                    }
                    for (int c = 0; c < 3; ++c) {
                        serial[i * 4 + c] = std::isfinite(original[i * 4 + c])
                                                ? (corr[c] == 0.0f ? original[i * 4 + c]
                                                                   : original[i * 4 + c] + corr[c])
                                                : 0.0f;
                    }
                }
            }
        }
        if (!isLinearBackfillHdr) {
            equal(parallel, serial);
        } else {
            closeVec(parallel, serial, 1e-5f);
        }
        s.detail.hueProtection = .4f;
        s.detail.darkProtection = .3f;
        s.detail.highlightProtection = .2f;
        s.detail.compression = .6f;
        s.detail.lowFrequency = .8f;
        s.detail.highFrequency = 1.2f;
        compositeProxyFrame(original, neural, w, h, s, parallel);
        row_detail::active = true;
        compositeProxyFrame(original, neural, w, h, s, serial);
        row_detail::active = false;
        equal(parallel, serial);
    }
    // Concurrent instances share a bounded pool and complete all callbacks
    // before their buffers are consumed or destroyed.
    Feature18Settings s;
    auto one = std::async(std::launch::async, [&] {
        std::vector<float> output;
        compositeProxyFrame(original, neural, w, h, s, output);
        return output;
    });
    std::vector<float> two;
    compositeProxyFrame(original, neural, w, h, s, two);
    equal(one.get(), two);
}
