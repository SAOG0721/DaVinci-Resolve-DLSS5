// SPDX-License-Identifier: GPL-3.0-only
#include "ColorPipeline.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "ParallelRows.h"

namespace resolve_dlss5 {
namespace {
float finite(float x) noexcept { return std::isfinite(x) ? x : 0.0f; }
bool allFinite(Rgb x) noexcept {
    return std::isfinite(x[0]) && std::isfinite(x[1]) && std::isfinite(x[2]);
}
float signedPow(float x, float p) noexcept { return std::copysign(std::pow(std::abs(x), p), x); }
float srgbToLinear(float x) noexcept {
    const float a = std::abs(x);
    return std::copysign(a <= .04045f ? a / 12.92f : std::pow((a + .055f) / 1.055f, 2.4f), x);
}
float linearToSrgb(float x) noexcept {
    const float a = std::abs(x);
    return std::copysign(a <= .0031308f ? 12.92f * a : 1.055f * std::pow(a, 1.0f / 2.4f) - .055f,
                         x);
}
Rgb to709(Rgb x) noexcept {
    return {1.660491f * x[0] - .587641f * x[1] - .072850f * x[2],
            -.124550f * x[0] + 1.132900f * x[1] - .008349f * x[2],
            -.018151f * x[0] - .100579f * x[1] + 1.118730f * x[2]};
}
Rgb to2020(Rgb x) noexcept {
    return {.627404f * x[0] + .329283f * x[1] + .043313f * x[2],
            .069097f * x[0] + .919540f * x[1] + .011362f * x[2],
            .016391f * x[0] + .088013f * x[1] + .895595f * x[2]};
}
constexpr double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 32.0;
constexpr double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 128.0, c3 = 2392.0 / 128.0;
float pqToNits(float x) noexcept {
    double v = std::pow(std::min<double>(std::abs(x), 1.0), 1.0 / m2);
    return std::copysign(
        static_cast<float>(
            10000.0 * std::pow(std::max(v - c1, 0.0) / std::max(c2 - c3 * v, 1e-12), 1.0 / m1)),
        x);
}
float nitsToPq(float x) noexcept {
    double v = std::pow(std::abs(x) / 10000.0, m1);
    return std::copysign(static_cast<float>(std::pow((c1 + c2 * v) / (1.0 + c3 * v), m2)), x);
}
constexpr float hlgA = .17883277f, hlgB = .28466892f, hlgC = .55991073f;
float hlgInverse(float x) noexcept {
    float v = std::abs(x);
    return std::copysign(v <= .5f ? v * v / 3.0f : (std::exp((v - hlgC) / hlgA) + hlgB) / 12.0f,
                         x);
}
float hlgForward(float x) noexcept {
    float v = std::abs(x);
    return std::copysign(
        v <= 1.0f / 12.0f ? std::sqrt(3.0f * v) : hlgA * std::log(12.0f * v - hlgB) + hlgC, x);
}
float luminance2020(Rgb x) noexcept { return .2627f * x[0] + .6780f * x[1] + .0593f * x[2]; }
float hlgGamma(const Feature18Settings& s) noexcept {
    return 1.2f + .42f * std::log10(s.peakNits / 1000.0f);
}
bool hdr(InputEncoding e) noexcept {
    return e == InputEncoding::Pq || e == InputEncoding::Hlg || e == InputEncoding::LinearScRgb ||
           e == InputEncoding::LinearRec2020;
}
Rgb hostLinear(Rgb x, const Feature18Settings& s) noexcept {
    const auto e = s.inputEncoding;
    for (float& v : x) {
        v = finite(v);
        if (e == InputEncoding::Automatic || e == InputEncoding::SdrSrgb)
            v = srgbToLinear(v);
        else if (e == InputEncoding::SdrRec709)
            v = signedPow(v, 2.4f);
        else if (e == InputEncoding::Pq)
            v = pqToNits(v) / s.referenceWhiteNits;
        else if (e == InputEncoding::Hlg)
            v = hlgInverse(v);
    }
    if (e == InputEncoding::Hlg) {
        const float lum = std::max(std::abs(luminance2020(x)), 1e-8f);
        const float gain = std::pow(lum, hlgGamma(s) - 1.0f) * s.peakNits / s.referenceWhiteNits;
        for (float& v : x) v *= gain;
    }
    if (e == InputEncoding::Pq || e == InputEncoding::Hlg || e == InputEncoding::LinearRec2020)
        x = to709(x);
    return x;
}
Rgb hostEncoded(Rgb x, const Feature18Settings& s) noexcept {
    const auto e = s.inputEncoding;
    if (e == InputEncoding::Pq || e == InputEncoding::Hlg || e == InputEncoding::LinearRec2020)
        x = to2020(x);
    if (e == InputEncoding::Hlg) {
        const float displayLum =
            std::max(std::abs(luminance2020(x)) * s.referenceWhiteNits / s.peakNits, 1e-8f);
        const float sceneLum = std::pow(displayLum, 1.0f / hlgGamma(s));
        const float gain =
            s.referenceWhiteNits / s.peakNits * std::pow(sceneLum, 1.0f - hlgGamma(s));
        for (float& v : x) v *= gain;
    }
    for (float& v : x) {
        if (e == InputEncoding::Automatic || e == InputEncoding::SdrSrgb)
            v = linearToSrgb(v);
        else if (e == InputEncoding::SdrRec709)
            v = signedPow(v, 1.0f / 2.4f);
        else if (e == InputEncoding::Pq)
            v = nitsToPq(v * s.referenceWhiteNits);
        else if (e == InputEncoding::Hlg)
            v = hlgForward(v);
        v = finite(v);
    }
    return x;
}
Rgb lab(Rgb x) noexcept {
    for (float& v : x) v = srgbToLinear(v);
    float l = std::cbrt(.4122214708f * x[0] + .5363325363f * x[1] + .0514459929f * x[2]);
    float m = std::cbrt(.2119034982f * x[0] + .6806995451f * x[1] + .1073969566f * x[2]);
    float b = std::cbrt(.0883024619f * x[0] + .2817188376f * x[1] + .6299787005f * x[2]);
    return {.2104542553f * l + .7936177850f * m - .0040720468f * b,
            1.9779984951f * l - 2.4285922050f * m + .4505937099f * b,
            .0259040371f * l + .7827717662f * m - .8086757660f * b};
}
Rgb labToLinear(Rgb x) noexcept {
    float l = x[0] + .3963377774f * x[1] + .2158037573f * x[2];
    float m = x[0] - .1055613458f * x[1] - .0638541728f * x[2];
    float b = x[0] - .0894841775f * x[1] - 1.2914855480f * x[2];
    l = l * l * l;
    m = m * m * m;
    b = b * b * b;
    return {4.0767416621f * l - 3.3077115913f * m + .2309699292f * b,
            -1.2684380046f * l + 2.6097574011f * m - .3413193965f * b,
            -.0041960863f * l - .7034186147f * m + 1.7076147010f * b};
}
Rgb unlab(Rgb x) noexcept {
    const Rgb lin = labToLinear(x);
    return {linearToSrgb(lin[0]), linearToSrgb(lin[1]), linearToSrgb(lin[2])};
}
bool inLinearSdrGamut(Rgb c) noexcept {
    return c[0] >= -1e-6f && c[1] >= -1e-6f && c[2] >= -1e-6f && c[0] <= 1.000001f &&
           c[1] <= 1.000001f && c[2] <= 1.000001f;
}
Rgb mapLab(Rgb x, float& scale) noexcept {
    x[0] = std::clamp(x[0], 0.0f, 1.0f);
    Rgb lin = labToLinear(x);
    scale = 1.0f;
    if (!inLinearSdrGamut(lin)) {
        float lo = 0.0f, hi = 1.0f;
        for (int i = 0; i < 24; ++i) {
            const float a = (lo + hi) * 0.5f;
            if (inLinearSdrGamut(labToLinear({x[0], x[1] * a, x[2] * a})))
                lo = a;
            else
                hi = a;
        }
        scale = lo;
        lin = labToLinear({x[0], x[1] * lo, x[2] * lo});
    }
    return {std::clamp(linearToSrgb(lin[0]), 0.0f, 1.0f),
            std::clamp(linearToSrgb(lin[1]), 0.0f, 1.0f),
            std::clamp(linearToSrgb(lin[2]), 0.0f, 1.0f)};
}
float smooth(float a, float b, float x) noexcept {
    const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}
bool isNeutralPerceptual(const DetailSettings& s) noexcept {
    return s.strength == 1.0f && s.chroma == 1.0f && s.lightness == 1.0f && s.darkening == 1.0f &&
           s.brightening == 1.0f && s.midtone == 1.0f && s.hueProtection == 0.0f &&
           s.chromaProtection == 0.0f && s.darkProtection == 0.0f &&
           s.highlightProtection == 0.0f && s.compression == 0.0f;
}
// Magpie 0.6.14 ApplyOklabControls (unsigned/signed unbounded output; gamut map deferred).
Rgb applyOklabControlsUnbounded(Rgb o, Rgb n, const DetailSettings& s,
                                ControlMetrics& metrics) noexcept {
    metrics = ControlMetrics{};
    if (!allFinite(o)) return {0.0f, 0.0f, 0.0f};
    if (!allFinite(n)) return o;
    if (s.strength == 0.0f || (o[0] == n[0] && o[1] == n[1] && o[2] == n[2])) {
        return o;
    }
    if (isNeutralPerceptual(s) && s.diagnosticView == DiagnosticView::Off) {
        return n;
    }
    const Rgb residual{(n[0] - o[0]) * s.strength, (n[1] - o[1]) * s.strength,
                       (n[2] - o[2]) * s.strength};
    const Rgb candidate{o[0] + residual[0], o[1] + residual[1], o[2] + residual[2]};
    const Rgb base = lab(o);
    const Rgb target = lab(candidate);
    Rgb d{target[0] - base[0], target[1] - base[1], target[2] - base[2]};

    d[0] = (std::min(d[0], 0.0f) * s.darkening + std::max(d[0], 0.0f) * s.brightening) *
           s.lightness;
    const float shadowZone = 1.0f - smooth(.08f, .35f, base[0]);
    const float highlightZone = smooth(.72f, .98f, base[0]);
    const float midtoneZone = 1.0f - shadowZone - highlightZone;
    d[0] *= 1.0f + (s.midtone - 1.0f) * midtoneZone;

    d[1] *= s.chroma;
    d[2] *= s.chroma;

    if (s.hueProtection > 0.0f) {
        const float c = std::hypot(base[1], base[2]);
        const float w = s.hueProtection * smooth(0.0f, .02f, c);
        const float invC = 1.0f / std::max(c, 1e-12f);
        const float nx = base[1] * invC;
        const float ny = base[2] * invC;
        const float tx = base[1] + d[1];
        const float ty = base[2] + d[2];
        const float projection = std::max(tx * nx + ty * ny, 0.0f);
        const float px = nx * projection;
        const float py = ny * projection;
        d[1] = tx + (px - tx) * w - base[1];
        d[2] = ty + (py - ty) * w - base[2];
    }

    const float chromaKeep = 1.0f - std::clamp(s.chromaProtection, 0.0f, 1.0f);
    d[1] *= chromaKeep;
    d[2] *= chromaKeep;

    const float dark = s.darkProtection * shadowZone;
    float bright = s.highlightProtection * highlightZone;
    const Rgb postOklab = unlab({base[0] + d[0], base[1] + d[1], base[2] + d[2]});
    float headroom = 0.0f;
    for (int i = 0; i < 3; ++i) {
        headroom = std::max(headroom, std::max(postOklab[i] - o[i], 0.0f) / (1.0f - o[i] + 1e-4f));
    }
    bright *= 0.5f + 0.5f * smooth(0.0f, .02f, d[0]);
    bright = std::max(bright, s.highlightProtection * highlightZone * smooth(.5f, 2.0f, headroom));
    metrics.protection = (1.0f - dark) * (1.0f - bright);
    for (float& v : d) v *= metrics.protection;

    const float magnitude = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (magnitude > .04f) {
        const float excess = magnitude - .04f;
        const float compressed = .04f + excess / (1.0f + excess / .12f);
        metrics.compression = 1.0f + s.compression * (compressed / magnitude - 1.0f);
    } else {
        metrics.compression = 1.0f;
    }
    for (float& v : d) v *= metrics.compression;

    metrics.deltaL = d[0];
    metrics.deltaC = std::hypot(d[1], d[2]);
    return unlab({base[0] + d[0], base[1] + d[1], base[2] + d[2]});
}
}  // namespace

bool validColorSettings(const Feature18Settings& s) noexcept {
    bool valid = std::isfinite(s.referenceWhiteNits) && s.referenceWhiteNits >= 1.0f &&
                 std::isfinite(s.peakNits) && s.peakNits >= 100.0f &&
                 s.peakNits >= s.referenceWhiteNits && s.peakNits <= 10000.0f &&
                 std::isfinite(s.paperWhiteScale) && s.paperWhiteScale >= .1f &&
                 s.paperWhiteScale <= 8.0f && std::isfinite(s.hdrTransferStrength) &&
                 s.hdrTransferStrength >= 0.0f && s.hdrTransferStrength <= 1.0f &&
                 static_cast<int>(s.inputEncoding) >= 0 && static_cast<int>(s.inputEncoding) <= 6 &&
                 static_cast<int>(s.modelPreset) >= 0 && static_cast<int>(s.modelPreset) <= 2 &&
                 s.inferenceScalePercent >= 25 && s.inferenceScalePercent <= 100 &&
                 static_cast<int>(s.detail.diagnosticView) >= 0 &&
                 static_cast<int>(s.detail.diagnosticView) <= 7;
    for (float x :
         {s.detail.strength, s.detail.lightness, s.detail.chroma, s.detail.darkening,
          s.detail.brightening, s.detail.midtone, s.detail.lowFrequency, s.detail.highFrequency})
        valid &= std::isfinite(x) && x >= 0.0f && x <= 2.0f;
    for (float x : {s.detail.hueProtection, s.detail.chromaProtection, s.detail.darkProtection,
                    s.detail.highlightProtection, s.detail.compression})
        valid &= std::isfinite(x) && x >= 0.0f && x <= 1.0f;
    return valid;
}

Rgb encodeNeuralProxy(Rgb host, const Feature18Settings& s) noexcept {
    if (s.inputEncoding == InputEncoding::Automatic || s.inputEncoding == InputEncoding::SdrSrgb) {
        for (float& v : host) v = std::clamp(finite(v), 0.0f, 1.0f);
        return host;
    }
    Rgb x = hostLinear(host, s);
    const float range = std::asinh(s.peakNits / s.referenceWhiteNits * s.paperWhiteScale);
    for (float& v : x) {
        if (hdr(s.inputEncoding))
            v = .94f * std::asinh(std::max(v, 0.0f) * s.paperWhiteScale) / range;
        else
            v = linearToSrgb(v);
        v = std::clamp(finite(v), 0.0f, 1.0f);
    }
    return x;
}

Rgb decodeNeuralProxy(Rgb x, const Feature18Settings& s) noexcept {
    if (s.inputEncoding == InputEncoding::Automatic || s.inputEncoding == InputEncoding::SdrSrgb) {
        for (float& v : x) v = std::clamp(finite(v), 0.0f, 1.0f);
        return x;
    }
    const float range = std::asinh(s.peakNits / s.referenceWhiteNits * s.paperWhiteScale);
    for (float& v : x) {
        v = std::clamp(finite(v), 0.0f, 1.0f);
        v = hdr(s.inputEncoding) ? std::sinh(v / .94f * range) / s.paperWhiteScale
                                 : srgbToLinear(v);
    }
    return hostEncoded(x, s);
}

Rgba8 quantizeNeuralProxy(Rgb x) noexcept {
    return {static_cast<std::uint8_t>(std::lround(std::clamp(finite(x[0]), 0.0f, 1.0f) * 255.0f)),
            static_cast<std::uint8_t>(std::lround(std::clamp(finite(x[1]), 0.0f, 1.0f) * 255.0f)),
            static_cast<std::uint8_t>(std::lround(std::clamp(finite(x[2]), 0.0f, 1.0f) * 255.0f)),
            255};
}

Rgb unpackProxy(Rgba8 x) noexcept { return {x[0] / 255.0f, x[1] / 255.0f, x[2] / 255.0f}; }

Rgb finalizeSdrColor(Rgb color, float* gamutScale) noexcept {
    float scale = 1.0f;
    if (!allFinite(color)) {
        if (gamutScale) *gamutScale = 0.0f;
        return {0.0f, 0.0f, 0.0f};
    }
    if (color[0] >= 0.0f && color[1] >= 0.0f && color[2] >= 0.0f && color[0] <= 1.0f &&
        color[1] <= 1.0f && color[2] <= 1.0f) {
        if (gamutScale) *gamutScale = 1.0f;
        return color;
    }
    const Rgb mapped = mapLab(lab(color), scale);
    if (gamutScale) *gamutScale = scale;
    return mapped;
}

Rgb controlProxy(Rgb o, Rgb n, const DetailSettings& s, ControlMetrics* out) noexcept {
    ControlMetrics metrics;
    const Rgb unbounded = applyOklabControlsUnbounded(o, n, s, metrics);
    const Rgb result = finalizeSdrColor(unbounded, &metrics.gamut);
    if (out) *out = metrics;
    return result;
}

Rgb diagnosticPixel(Rgb o, Rgb rawNeural, Rgb controlled, const ControlMetrics& metrics,
                    DiagnosticView view) noexcept {
    auto sat = [](float v) noexcept { return std::clamp(finite(v), 0.0f, 1.0f); };
    switch (view) {
        case DiagnosticView::RawResidual:
            return {sat(0.5f + (rawNeural[0] - o[0]) * 4.0f),
                    sat(0.5f + (rawNeural[1] - o[1]) * 4.0f),
                    sat(0.5f + (rawNeural[2] - o[2]) * 4.0f)};
        case DiagnosticView::ControlledResidual:
            return {sat(0.5f + (controlled[0] - o[0]) * 4.0f),
                    sat(0.5f + (controlled[1] - o[1]) * 4.0f),
                    sat(0.5f + (controlled[2] - o[2]) * 4.0f)};
        case DiagnosticView::LightnessDelta: {
            const float v = sat(0.5f + metrics.deltaL * 4.0f);
            return {v, v, v};
        }
        case DiagnosticView::ChromaDelta: {
            const Rgb lo = lab(o);
            const Rgb lc = lab(controlled);
            const float v = sat(std::hypot(lc[1] - lo[1], lc[2] - lo[2]) * 4.0f);
            return {v, v, v};
        }
        case DiagnosticView::ProtectionWeight: {
            const float v = sat(metrics.protection);
            return {v, v, v};
        }
        case DiagnosticView::GamutScale: {
            const float v = sat(metrics.gamut);
            return {v, v, v};
        }
        case DiagnosticView::CompressionScale: {
            const float v = sat(metrics.compression);
            return {v, v, v};
        }
        case DiagnosticView::Off:
        default:
            return controlled;
    }
}

Rgb netHostCorrection(Rgb baseline, Rgb controlled, const Feature18Settings& s) noexcept {
    if (baseline == controlled || s.detail.strength == 0.0f) return {};
    const Rgb safeControlled = finalizeSdrColor(controlled);
    const Rgb a = decodeNeuralProxy(baseline, s);
    const Rgb b = decodeNeuralProxy(safeControlled, s);
    const float strength = hdr(s.inputEncoding) ? std::clamp(s.hdrTransferStrength, 0.0f, 1.0f) : 1.0f;
    return {finite((b[0] - a[0]) * strength), finite((b[1] - a[1]) * strength),
            finite((b[2] - a[2]) * strength)};
}

void controlFrame(std::span<const Rgba8> baseline, std::span<const Rgba8> neural, int width,
                  int height, const DetailSettings& s, std::vector<Rgb>& controlled,
                  std::vector<ControlMetrics>* metrics) {
    if (width <= 0 || height <= 0 || baseline.size() != static_cast<size_t>(width) * height ||
        neural.size() != baseline.size())
        throw std::invalid_argument("Invalid proxy frame extent");
    controlled.resize(baseline.size());
    if (metrics) metrics->resize(baseline.size());

    const bool splitFrequency =
        (s.lowFrequency != 1.0f || s.highFrequency != 1.0f) && s.strength != 0.0f;

    // Magpie 0.6.14 order: 3x3 edge-aware low/high frequency split on RAW total
    // residual FIRST, followed by a single ApplyOklabControls pass and final
    // gamut mapping.
    parallelRows(height, baseline.size(), [&](int y) noexcept {
        for (int x = 0; x < width; ++x) {
            const size_t p = static_cast<size_t>(y) * width + x;
            const Rgb o = unpackProxy(baseline[p]);
            Rgb n = unpackProxy(neural[p]);
            if (splitFrequency) {
                Rgb low{};
                float mass = 0.0f;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int qy = std::clamp(y + dy, 0, height - 1);
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int qx = std::clamp(x + dx, 0, width - 1);
                        const size_t q = static_cast<size_t>(qy) * width + qx;
                        const Rgb guide = unpackProxy(baseline[q]);
                        const Rgb res = unpackProxy(neural[q]);
                        float diff2 = 0.0f;
                        for (int c = 0; c < 3; ++c) {
                            const float d = guide[c] - o[c];
                            diff2 += d * d;
                        }
                        const float spatial = (dx == 0 ? 2.0f : 1.0f) * (dy == 0 ? 2.0f : 1.0f);
                        const float w = spatial * std::exp(-diff2 / .005f);
                        for (int c = 0; c < 3; ++c) low[c] += (res[c] - guide[c]) * w;
                        mass += w;
                    }
                }
                const float invMass = 1.0f / std::max(mass, 1e-12f);
                for (int c = 0; c < 3; ++c) {
                    low[c] *= invMass;
                    const float rawRes = n[c] - o[c];
                    n[c] = o[c] + s.lowFrequency * low[c] + s.highFrequency * (rawRes - low[c]);
                }
            }
            ControlMetrics m;
            const Rgb unbounded = applyOklabControlsUnbounded(o, n, s, m);
            const Rgb finalized = finalizeSdrColor(unbounded, &m.gamut);
            controlled[p] = s.diagnosticView == DiagnosticView::Off
                                ? finalized
                                : diagnosticPixel(o, unpackProxy(neural[p]), unbounded, m,
                                                  s.diagnosticView);
            if (metrics) (*metrics)[p] = m;
        }
    });
}

void compositeProxyFrame(std::span<const float> original, std::span<const float> neural, int width,
                         int height, const Feature18Settings& settings,
                         std::vector<float>& output) {
    const size_t count = static_cast<size_t>(width) * height;
    if (width <= 0 || height <= 0 || original.size() != count * 4 || neural.size() != count * 4 ||
        !validColorSettings(settings))
        throw std::invalid_argument("Invalid composite frame or color settings");
    if (settings.detail == DetailSettings{}) {
        output.resize(original.size());
        parallelRows(height, count, [&](int y) noexcept {
            const size_t end = static_cast<size_t>(y + 1) * width;
            for (size_t i = static_cast<size_t>(y) * width; i < end; ++i) {
                Rgb rgb{original[i * 4], original[i * 4 + 1], original[i * 4 + 2]};
                const float a = original[i * 4 + 3];
                if (settings.premultiplied)
                    for (float& v : rgb) v = std::isfinite(a) && a > 1e-6f ? v / a : 0.0f;
                const auto baseline = quantizeNeuralProxy(encodeNeuralProxy(rgb, settings));
                const auto proxy =
                    quantizeNeuralProxy({neural[i * 4], neural[i * 4 + 1], neural[i * 4 + 2]});
                const auto delta =
                    netHostCorrection(unpackProxy(baseline), unpackProxy(proxy), settings);
                const float gain =
                    settings.premultiplied ? (std::isfinite(a) && a > 1e-6f ? a : 0.0f) : 1.0f;
                for (int c = 0; c < 3; ++c) {
                    const float correction = delta[c] * gain;
                    output[i * 4 + c] = std::isfinite(original[i * 4 + c])
                                            ? (correction == 0.0f ? original[i * 4 + c]
                                                                  : original[i * 4 + c] + correction)
                                            : 0.0f;
                }
                output[i * 4 + 3] = a;
            }
        });
        return;
    }
    std::vector<Rgba8> baseline(count), proxy(count);
    parallelRows(height, count, [&](int y) noexcept {
        const size_t end = static_cast<size_t>(y + 1) * width;
        for (size_t i = static_cast<size_t>(y) * width; i < end; ++i) {
            Rgb rgb{original[i * 4], original[i * 4 + 1], original[i * 4 + 2]};
            const float a = original[i * 4 + 3];
            if (settings.premultiplied)
                for (float& v : rgb) v = std::isfinite(a) && a > 1e-6f ? v / a : 0.0f;
            baseline[i] = quantizeNeuralProxy(encodeNeuralProxy(rgb, settings));
            proxy[i] = quantizeNeuralProxy({neural[i * 4], neural[i * 4 + 1], neural[i * 4 + 2]});
        }
    });
    std::vector<Rgb> controlled;
    controlFrame(baseline, proxy, width, height, settings.detail, controlled);
    output.resize(original.size());
    if (settings.detail.diagnosticView != DiagnosticView::Off) {
        parallelRows(height, count, [&](int y) noexcept {
            const size_t end = static_cast<size_t>(y + 1) * width;
            for (size_t i = static_cast<size_t>(y) * width; i < end; ++i) {
                output[i * 4] = controlled[i][0];
                output[i * 4 + 1] = controlled[i][1];
                output[i * 4 + 2] = controlled[i][2];
                output[i * 4 + 3] = original[i * 4 + 3];
            }
        });
        return;
    }
    parallelRows(height, count, [&](int y) noexcept {
        const size_t end = static_cast<size_t>(y + 1) * width;
        for (size_t i = static_cast<size_t>(y) * width; i < end; ++i) {
            const Rgb delta = netHostCorrection(unpackProxy(baseline[i]), controlled[i], settings);
            const float a = original[i * 4 + 3];
            const float gain =
                settings.premultiplied ? (std::isfinite(a) && a > 1e-6f ? a : 0.0f) : 1.0f;
            for (int c = 0; c < 3; ++c) {
                const float correction = delta[c] * gain;
                output[i * 4 + c] =
                    std::isfinite(original[i * 4 + c])
                        ? (correction == 0.0f ? original[i * 4 + c]
                                              : original[i * 4 + c] + correction)
                        : 0.0f;
            }
            output[i * 4 + 3] = a;
        }
    });
}
}  // namespace resolve_dlss5
