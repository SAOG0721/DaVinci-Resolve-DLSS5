// SPDX-License-Identifier: GPL-3.0-only
// Unified D3D12 compute shaders for Resolve DLSS5 v0.5.0
// Synced with Magpie Experimental v0.6.14 (DLSSNRColorShader, DLSSNRDetailShader,
// Lanczos2 downsample, Catmull-Rom upsample, guidance downsample).

cbuffer NeuralParams : register(b0) {
    uint2 SourceExtent;
    uint2 TargetExtent;

    uint InputEncoding;       // 0=Auto,1=sRGB,2=Linear709,3=PQ,4=Rec709,5=HLG,6=Linear2020
    uint Premultiplied;
    uint FlipY;               // 1 = Host buffer is bottom-left (OFX), 0 = top-left
    uint WriteGuide;          // 1 = Also output packed RGBA8 guide for TemporalGpu

    float ReferenceWhiteNits;
    float PeakNits;
    float PaperWhiteScale;
    float HdrTransferStrength;

    float ResidualMultiplier;
    float ResidualSaturation;
    float ResidualLightness;
    float ShadowStructureMultiplier;

    float ReflectionGlowMultiplier;
    float MidtoneStrength;
    float HueProtection;
    float ChromaProtection;

    float DarkProtection;
    float HighlightProtection;
    float LocalCompression;
    float LowFrequencyGain;

    float DetailGain;
    uint DebugView;           // 0=Off, 1..7 = Magpie 0.6.14 DiagnosticView
    uint OutputView;          // 0=Processed, 1=Difference x10, 2=Split View, 3=Original
    float OutputMix;

    float SplitPosition;      // 0..1
    uint HasConfidence;       // 1 = InputConfidence buffer valid in DownsampleGuidance
    uint HasMotion;           // 1 = InputMotion buffer valid in DownsampleGuidance
    uint Padding0;
};

// --- Color space helpers (matching ColorPipeline.cpp & Magpie 0.6.14) ---

float Finite(float x) {
    return isfinite(x) ? x : 0.0;
}

float SignedPow(float x, float p) {
    float a = abs(x);
    float r = a > 0.0 ? pow(a, p) : 0.0;
    return x < 0.0 ? -r : r;
}

float DecodeSDR(float v) {
    float a = abs(v);
    float r = a <= 0.04045 ? a / 12.92 : pow((a + 0.055) / 1.055, 2.4);
    return v < 0.0 ? -r : r;
}

float EncodeSDR(float v) {
    float a = abs(v);
    float r = a <= 0.0031308 ? a * 12.92 : 1.055 * pow(a, 1.0 / 2.4) - 0.055;
    return v < 0.0 ? -r : r;
}

float3 DecodeRGB(float3 c) { return float3(DecodeSDR(c.r), DecodeSDR(c.g), DecodeSDR(c.b)); }
float3 EncodeRGB(float3 c) { return float3(EncodeSDR(c.r), EncodeSDR(c.g), EncodeSDR(c.b)); }

float3 To709(float3 x) {
    return float3(
        1.660491 * x.r - 0.587641 * x.g - 0.072850 * x.b,
        -0.124550 * x.r + 1.132900 * x.g - 0.008349 * x.b,
        -0.018151 * x.r - 0.100579 * x.g + 1.118730 * x.b);
}

float3 To2020(float3 x) {
    return float3(
        0.627404 * x.r + 0.329283 * x.g + 0.043313 * x.b,
        0.069097 * x.r + 0.919540 * x.g + 0.011362 * x.b,
        0.016391 * x.r + 0.088013 * x.g + 0.895595 * x.b);
}

float PqToNits(float x) {
    static const float m1 = 2610.0 / 16384.0;
    static const float m2 = 2523.0 / 32.0;
    static const float c1 = 3424.0 / 4096.0;
    static const float c2 = 2413.0 / 128.0;
    static const float c3 = 2392.0 / 128.0;
    float a = min(abs(x), 1.0);
    float v = a > 0.0 ? pow(a, 1.0 / m2) : 0.0;
    float num = max(v - c1, 0.0);
    float den = max(c2 - c3 * v, 1e-12);
    float r = num > 0.0 ? 10000.0 * pow(num / den, 1.0 / m1) : 0.0;
    return x < 0.0 ? -r : r;
}

float NitsToPq(float x) {
    static const float m1 = 2610.0 / 16384.0;
    static const float m2 = 2523.0 / 32.0;
    static const float c1 = 3424.0 / 4096.0;
    static const float c2 = 2413.0 / 128.0;
    static const float c3 = 2392.0 / 128.0;
    float a = abs(x) / 10000.0;
    float v = a > 0.0 ? pow(a, m1) : 0.0;
    float r = pow((c1 + c2 * v) / (1.0 + c3 * v), m2);
    return x < 0.0 ? -r : r;
}

float HlgInverse(float x) {
    static const float hlgA = 0.17883277;
    static const float hlgB = 0.28466892;
    static const float hlgC = 0.55991073;
    float v = abs(x);
    float r = v <= 0.5 ? (v * v / 3.0) : ((exp((v - hlgC) / hlgA) + hlgB) / 12.0);
    return x < 0.0 ? -r : r;
}

float HlgForward(float x) {
    static const float hlgA = 0.17883277;
    static const float hlgB = 0.28466892;
    static const float hlgC = 0.55991073;
    float v = abs(x);
    float r = v <= (1.0 / 12.0) ? sqrt(3.0 * v) : (hlgA * log(max(12.0 * v - hlgB, 1e-12)) + hlgC);
    return x < 0.0 ? -r : r;
}

float Luminance2020(float3 x) { return dot(x, float3(0.2627, 0.6780, 0.0593)); }
float HlgGamma() { return 1.2 + 0.42 * log10(PeakNits / 1000.0); }
bool IsHdrEncoding() { return InputEncoding == 2 || InputEncoding == 3 || InputEncoding == 5 || InputEncoding == 6; }

float Asinh(float x) { return log(x + sqrt(x * x + 1.0)); }
float Sinh(float x) { return 0.5 * (exp(x) - exp(-x)); }

float3 HostLinear(float3 x) {
    x = float3(Finite(x.r), Finite(x.g), Finite(x.b));
    if (InputEncoding == 0 || InputEncoding == 1) {
        x = DecodeRGB(x);
    } else if (InputEncoding == 4) {
        x = float3(SignedPow(x.r, 2.4), SignedPow(x.g, 2.4), SignedPow(x.b, 2.4));
    } else if (InputEncoding == 3) {
        x = float3(PqToNits(x.r), PqToNits(x.g), PqToNits(x.b)) / ReferenceWhiteNits;
    } else if (InputEncoding == 5) {
        x = float3(HlgInverse(x.r), HlgInverse(x.g), HlgInverse(x.b));
        float lum = max(abs(Luminance2020(x)), 1e-8);
        float gain = pow(lum, HlgGamma() - 1.0) * PeakNits / ReferenceWhiteNits;
        x *= gain;
    }
    if (InputEncoding == 3 || InputEncoding == 5 || InputEncoding == 6) {
        x = To709(x);
    }
    return x;
}

float3 HostEncoded(float3 x) {
    if (InputEncoding == 3 || InputEncoding == 5 || InputEncoding == 6) {
        x = To2020(x);
    }
    if (InputEncoding == 5) {
        float g = HlgGamma();
        float displayLum = max(abs(Luminance2020(x)) * ReferenceWhiteNits / PeakNits, 1e-8);
        float sceneLum = pow(displayLum, 1.0 / g);
        float gain = ReferenceWhiteNits / PeakNits * pow(sceneLum, 1.0 - g);
        x *= gain;
    }
    if (InputEncoding == 0 || InputEncoding == 1) {
        x = EncodeRGB(x);
    } else if (InputEncoding == 4) {
        x = float3(SignedPow(x.r, 1.0 / 2.4), SignedPow(x.g, 1.0 / 2.4), SignedPow(x.b, 1.0 / 2.4));
    } else if (InputEncoding == 3) {
        x = float3(NitsToPq(x.r * ReferenceWhiteNits), NitsToPq(x.g * ReferenceWhiteNits),
                   NitsToPq(x.b * ReferenceWhiteNits));
    } else if (InputEncoding == 5) {
        x = float3(HlgForward(x.r), HlgForward(x.g), HlgForward(x.b));
    }
    return float3(Finite(x.r), Finite(x.g), Finite(x.b));
}

float3 EncodeNeuralProxy(float3 host) {
    if (InputEncoding == 0 || InputEncoding == 1) {
        return saturate(float3(Finite(host.r), Finite(host.g), Finite(host.b)));
    }
    float3 x = HostLinear(host);
    if (IsHdrEncoding()) {
        float range = Asinh(PeakNits / ReferenceWhiteNits * PaperWhiteScale);
        x = float3(
            0.94 * Asinh(max(x.r, 0.0) * PaperWhiteScale) / range,
            0.94 * Asinh(max(x.g, 0.0) * PaperWhiteScale) / range,
            0.94 * Asinh(max(x.b, 0.0) * PaperWhiteScale) / range);
    } else {
        x = EncodeRGB(x);
    }
    return saturate(float3(Finite(x.r), Finite(x.g), Finite(x.b)));
}

float3 DecodeNeuralProxy(float3 x) {
    x = saturate(float3(Finite(x.r), Finite(x.g), Finite(x.b)));
    if (InputEncoding == 0 || InputEncoding == 1) {
        return x;
    }
    if (IsHdrEncoding()) {
        float range = Asinh(PeakNits / ReferenceWhiteNits * PaperWhiteScale);
        x = float3(
            Sinh(x.r / 0.94 * range) / PaperWhiteScale,
            Sinh(x.g / 0.94 * range) / PaperWhiteScale,
            Sinh(x.b / 0.94 * range) / PaperWhiteScale);
    } else {
        x = DecodeRGB(x);
    }
    return HostEncoded(x);
}

// --- Oklab & SDR gamut mapping (verbatim Magpie 0.6.14) ---

float3 LinearToLab(float3 c) {
    float3 lms = float3(
        dot(c, float3(0.4122214708, 0.5363325363, 0.0514459929)),
        dot(c, float3(0.2119034982, 0.6806995451, 0.1073969566)),
        dot(c, float3(0.0883024619, 0.2817188376, 0.6299787005)));
    lms = sign(lms) * pow(abs(lms), 1.0 / 3.0);
    return float3(
        dot(lms, float3(0.2104542553, 0.7936177850, -0.0040720468)),
        dot(lms, float3(1.9779984951, -2.4285922050, 0.4505937099)),
        dot(lms, float3(0.0259040371, 0.7827717662, -0.8086757660)));
}

float3 LabToLinear(float3 c) {
    float3 v = float3(
        c.x + 0.3963377774 * c.y + 0.2158037573 * c.z,
        c.x - 0.1055613458 * c.y - 0.0638541728 * c.z,
        c.x - 0.0894841775 * c.y - 1.2914855480 * c.z);
    v = v * v * v;
    return float3(
        dot(v, float3(4.0767416621, -3.3077115913, 0.2309699292)),
        dot(v, float3(-1.2684380046, 2.6097574011, -0.3413193965)),
        dot(v, float3(-0.0041960863, -0.7034186147, 1.7076147010)));
}

float3 RGBToLab(float3 c) { return LinearToLab(DecodeRGB(c)); }

bool InSDRGamut(float3 c) { return all(c >= -1e-6) && all(c <= 1.000001); }

float3 MapLab(float3 lab, out float scale) {
    lab.x = saturate(lab.x);
    float3 rgb = LabToLinear(lab);
    scale = 1.0;
    if (!InSDRGamut(rgb)) {
        float lo = 0.0, hi = 1.0;
        [loop] for (int k = 0; k < 24; ++k) {
            float mid = (lo + hi) * 0.5;
            float3 trial = LabToLinear(float3(lab.x, lab.yz * mid));
            if (InSDRGamut(trial)) lo = mid; else hi = mid;
        }
        scale = lo;
        rgb = LabToLinear(float3(lab.x, lab.yz * lo));
    }
    return saturate(EncodeRGB(rgb));
}

float3 FinalizeSDRColor(float3 color, out float scale) {
    scale = 1.0;
    if (!all(isfinite(color))) { scale = 0.0; return 0.0; }
    if (all(color >= 0.0) && all(color <= 1.0)) return color;
    return MapLab(RGBToLab(color), scale);
}

// ============================================================================
// Entry 1: EncodeHostToProxy
// ============================================================================
StructuredBuffer<float4> EncHostInput : register(t0);
RWTexture2D<float4> EncProxyFull : register(u0);
RWStructuredBuffer<uint> EncGuideOut : register(u1);

[numthreads(8, 8, 1)]
void EncodeHostToProxy(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= SourceExtent)) return;
    uint hostY = FlipY != 0 ? (SourceExtent.y - 1 - tid.y) : tid.y;
    uint hostIdx = hostY * SourceExtent.x + tid.x;
    float4 src = EncHostInput[hostIdx];
    float3 rgb = src.rgb;
    float a = src.a;
    if (Premultiplied != 0) {
        rgb = (isfinite(a) && a > 1e-6) ? (rgb / a) : 0.0;
    }
    float3 proxy = EncodeNeuralProxy(rgb);
    float3 q = floor(proxy * 255.0 + 0.5) / 255.0;
    EncProxyFull[tid.xy] = float4(q, 1.0);
    if (WriteGuide != 0) {
        uint r = (uint)clamp(floor(proxy.r * 255.0 + 0.5), 0.0, 255.0);
        uint g = (uint)clamp(floor(proxy.g * 255.0 + 0.5), 0.0, 255.0);
        uint b = (uint)clamp(floor(proxy.b * 255.0 + 0.5), 0.0, 255.0);
        bool valid = all(isfinite(src.rgb)) && isfinite(a) && (Premultiplied == 0 || a > 1e-6);
        uint alpha = valid ? 255u : 0u;
        EncGuideOut[hostIdx] = r | (g << 8) | (b << 16) | (alpha << 24);
    }
}

// ============================================================================
// Entry 2 & 3: Lanczos2 Downsample (Vertical & Horizontal)
// ============================================================================
Texture2D<float4> DsInputColor : register(t0);
RWTexture2D<float4> DsOutputColor : register(u0);

float Sinc(float x) {
    if (abs(x) < 1e-5) return 1.0;
    x *= 3.14159265358979323846;
    return sin(x) / x;
}

float Lanczos2(float x) {
    return abs(x) < 2.0 ? Sinc(x) * Sinc(x * 0.5) : 0.0;
}

[numthreads(8, 8, 1)]
void DownsampleColorVertical(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= SourceExtent.x || tid.y >= TargetExtent.y) return;
    float scale = float(TargetExtent.y) / float(SourceExtent.y);
    float position = (float(tid.y) + 0.5) / scale - 0.5;
    float support = 2.0 / scale;
    int first = int(ceil(position - support));
    int last = int(floor(position + support));
    float4 total = 0.0;
    float totalWeight = 0.0;
    [loop] for (int y = first; y <= last; ++y) {
        float weight = Lanczos2((float(y) - position) * scale);
        total += DsInputColor.Load(int3(tid.x, clamp(y, 0, int(SourceExtent.y) - 1), 0)) * weight;
        totalWeight += weight;
    }
    DsOutputColor[tid.xy] = total / (abs(totalWeight) > 1e-6 ? totalWeight : 1.0);
}

[numthreads(8, 8, 1)]
void DownsampleColorHorizontal(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= TargetExtent)) return;
    float scale = float(TargetExtent.x) / float(SourceExtent.x);
    float position = (float(tid.x) + 0.5) / scale - 0.5;
    float support = 2.0 / scale;
    int first = int(ceil(position - support));
    int last = int(floor(position + support));
    float4 total = 0.0;
    float totalWeight = 0.0;
    [loop] for (int x = first; x <= last; ++x) {
        float weight = Lanczos2((float(x) - position) * scale);
        total += DsInputColor.Load(int3(clamp(x, 0, int(SourceExtent.x) - 1), tid.y, 0)) * weight;
        totalWeight += weight;
    }
    float4 res = total / (abs(totalWeight) > 1e-6 ? totalWeight : 1.0);
    DsOutputColor[tid.xy] = float4(saturate(res.rgb), 1.0);
}

// ============================================================================
// Entry 4: DownsampleGuidance (Motion FP32 -> R16G16_FLOAT @ TargetExtent)
// ============================================================================
StructuredBuffer<float2> GInputMotion : register(t0);
StructuredBuffer<float> GInputConfidence : register(t1);
RWTexture2D<float2> GOutputMotion : register(u0);

[numthreads(8, 8, 1)]
void DownsampleGuidance(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= TargetExtent)) return;
    if (HasMotion == 0) {
        GOutputMotion[tid.xy] = float2(0.0, 0.0);
        return;
    }
    if (SourceExtent.x == TargetExtent.x && SourceExtent.y == TargetExtent.y) {
        float2 mv = GInputMotion[tid.y * SourceExtent.x + tid.x];
        if (!all(isfinite(mv))) mv = 0.0;
        GOutputMotion[tid.xy] = clamp(mv, -65504.0, 65504.0);
        return;
    }
    float2 motionScale = float2(TargetExtent) / float2(SourceExtent);
    float2 sourceStart = float2(tid.xy) * float2(SourceExtent) / float2(TargetExtent);
    float2 sourceEnd = float2(tid.xy + 1) * float2(SourceExtent) / float2(TargetExtent);
    int2 first = int2(floor(sourceStart));
    int2 last = int2(ceil(sourceEnd));
    float2 motionTotal = 0.0;
    float2 weightedMotionTotal = 0.0;
    float confidenceTotal = 0.0;
    float totalWeight = 0.0;
    [loop] for (int y = first.y; y < last.y; ++y) {
        float wy = max(0.0, min(sourceEnd.y, float(y + 1)) - max(sourceStart.y, float(y)));
        [loop] for (int x = first.x; x < last.x; ++x) {
            float wx = max(0.0, min(sourceEnd.x, float(x + 1)) - max(sourceStart.x, float(x)));
            float w = wx * wy;
            int2 sp = clamp(int2(x, y), int2(0, 0), int2(SourceExtent) - 1);
            uint idx = uint(sp.y) * SourceExtent.x + uint(sp.x);
            float2 mv = GInputMotion[idx];
            if (!all(isfinite(mv))) mv = 0.0;
            float conf = HasConfidence != 0 ? saturate(GInputConfidence[idx]) : 1.0;
            motionTotal += mv * w;
            weightedMotionTotal += mv * conf * w;
            confidenceTotal += conf * w;
            totalWeight += w;
        }
    }
    float2 motion = confidenceTotal > 1e-6
                        ? (weightedMotionTotal / confidenceTotal)
                        : (motionTotal / max(totalWeight, 1e-6));
    GOutputMotion[tid.xy] = clamp(motion * motionScale, -65504.0, 65504.0);
}

// ============================================================================
// Entry 5: PrepareResidual (Magpie 0.6.14 DLSSNRDetailShader.h verbatim order)
// ============================================================================
Texture2D<float4> ReducedColor : register(t0);
Texture2D<float4> ReducedDenoised : register(t1);
RWTexture2D<float4> ControlledResidual : register(u0);

float3 ResidualZones(float lightness) {
    float shadow = 1.0 - smoothstep(0.08, 0.35, lightness);
    float highlight = smoothstep(0.72, 0.98, lightness);
    return float3(shadow, 1.0 - shadow - highlight, highlight);
}

float3 ApplyOklabControls(float3 original, float3 denoised, out float4 metrics) {
    metrics = float4(0.0, 1.0, 1.0, 1.0);
    float3 residual = (denoised - original) * ResidualMultiplier;
    if (ResidualMultiplier == 0.0 || all(residual == 0.0)) return original;
    float3 o = RGBToLab(original);
    float3 d = RGBToLab(original + residual) - o;
    d.x = (min(d.x, 0.0) * ShadowStructureMultiplier + max(d.x, 0.0) * ReflectionGlowMultiplier) * ResidualLightness;
    float3 zones = ResidualZones(o.x);
    d.x *= 1.0 + (MidtoneStrength - 1.0) * zones.y;
    d.yz *= ResidualSaturation;
    if (HueProtection > 0.0) {
        float c = length(o.yz);
        float weight = HueProtection * smoothstep(0.0, 0.02, c);
        float2 n = o.yz / max(c, 1e-12);
        float2 target = o.yz + d.yz;
        float2 protectedColor = n * max(dot(target, n), 0.0);
        d.yz = lerp(target, protectedColor, weight) - o.yz;
    }
    d.yz *= 1.0 - saturate(ChromaProtection);
    float dark = DarkProtection * zones.x;
    float bright = HighlightProtection * zones.z;
    float3 outward = max(EncodeRGB(LabToLinear(o + d)) - original, 0.0);
    float headroom = max(outward.r / (1.0 - original.r + 1e-4),
        max(outward.g / (1.0 - original.g + 1e-4), outward.b / (1.0 - original.b + 1e-4)));
    bright *= lerp(0.5, 1.0, smoothstep(0.0, 0.02, d.x));
    bright = max(bright, HighlightProtection * zones.z * smoothstep(0.5, 2.0, headroom));
    metrics.y = (1.0 - dark) * (1.0 - bright);
    d *= metrics.y;
    float magnitude = length(d);
    float excess = max(magnitude - 0.04, 0.0);
    float compressed = 0.04 + excess / (1.0 + excess / 0.12);
    metrics.z = lerp(1.0, compressed / max(magnitude, 1e-12), LocalCompression);
    if (magnitude <= 0.04) metrics.z = 1.0;
    d *= metrics.z;
    metrics.x = d.x;
    return EncodeRGB(LabToLinear(o + d));
}

float3 ControlledColor(int2 p, out float4 metrics) {
    float3 o = ReducedColor.Load(int3(p, 0)).rgb;
    float3 n = ReducedDenoised.Load(int3(p, 0)).rgb;
    metrics = float4(0.0, 1.0, 1.0, 1.0);
    if (!all(isfinite(o))) return 0.0;
    if (!all(isfinite(n))) return o;
    float3 residual = n - o;
    if (ResidualMultiplier == 0.0 || all(residual == 0.0)) return o;
    if (LowFrequencyGain != 1.0 || DetailGain != 1.0) {
        float3 low = 0.0;
        float mass = 0.0;
        [unroll] for (int y = -1; y <= 1; ++y) {
            [unroll] for (int x = -1; x <= 1; ++x) {
                int2 q = clamp(p + int2(x, y), 0, int2(TargetExtent) - 1);
                float3 guide = ReducedColor.Load(int3(q, 0)).rgb;
                float3 result = ReducedDenoised.Load(int3(q, 0)).rgb;
                if (!all(isfinite(guide)) || !all(isfinite(result))) continue;
                float3 diff = guide - o;
                float spatial = (x == 0 ? 2.0 : 1.0) * (y == 0 ? 2.0 : 1.0);
                float weight = spatial * exp(-dot(diff, diff) / 0.005);
                low += (result - guide) * weight;
                mass += weight;
            }
        }
        low /= max(mass, 1e-12);
        residual = LowFrequencyGain * low + DetailGain * (residual - low);
        n = o + residual;
    }
    if (ResidualMultiplier == 1.0 && ResidualSaturation == 1.0 && ResidualLightness == 1.0 &&
        ShadowStructureMultiplier == 1.0 && ReflectionGlowMultiplier == 1.0 && MidtoneStrength == 1.0 &&
        HueProtection == 0.0 && DarkProtection == 0.0 && HighlightProtection == 0.0 &&
        ChromaProtection == 0.0 && LocalCompression == 0.0 && DebugView == 0) {
        return n;
    }
    return ApplyOklabControls(o, n, metrics);
}

[numthreads(8, 8, 1)]
void PrepareResidual(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= TargetExtent)) return;
    int2 p = int2(tid.xy);
    float3 o = ReducedColor.Load(int3(p, 0)).rgb;
    if (!all(isfinite(o))) o = 0.0;
    float4 metrics;
    float3 color = ControlledColor(p, metrics);
    float3 residual = color - o;
    if (DebugView != 0 && DebugView != 6) {
        float3 raw = ReducedDenoised.Load(int3(p, 0)).rgb - o;
        if (DebugView == 1) color = saturate(0.5 + raw * 4.0);
        else if (DebugView == 2) color = saturate(0.5 + residual * 4.0);
        else if (DebugView == 3) color = saturate(0.5 + metrics.x * 4.0);
        else if (DebugView == 4) color = saturate(length((RGBToLab(o + residual) - RGBToLab(o)).yz) * 4.0);
        else if (DebugView == 5) color = metrics.y;
        else if (DebugView == 7) color = metrics.z;
    }
    ControlledResidual[p] = float4((DebugView != 0 && DebugView != 6) ? color : residual, 0.0);
}

// ============================================================================
// Entry 6: UpsampleResidualHorizontal (Catmull-Rom 4-tap)
// ============================================================================
Texture2D<float4> UpInputResidual : register(t0);
RWTexture2D<float4> UpHorizontalResidual : register(u0);

float CatmullRom(float x) {
    x = abs(x);
    if (x < 1.0) return ((1.5 * x - 2.5) * x) * x + 1.0;
    if (x < 2.0) return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
    return 0.0;
}

[numthreads(8, 8, 1)]
void UpsampleResidualHorizontal(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= SourceExtent.x || tid.y >= TargetExtent.y) return;
    if (SourceExtent.x == TargetExtent.x) {
        UpHorizontalResidual[tid.xy] = UpInputResidual.Load(int3(tid.xy, 0));
        return;
    }
    float reducedPosition = (float(tid.x) + 0.5) * float(TargetExtent.x) / float(SourceExtent.x) - 0.5;
    int center = int(floor(reducedPosition));
    float3 residual = 0.0;
    float totalWeight = 0.0;
    [unroll] for (int x = -1; x <= 2; ++x) {
        float weight = CatmullRom(reducedPosition - float(center + x));
        int sampleX = clamp(center + x, 0, int(TargetExtent.x) - 1);
        residual += UpInputResidual.Load(int3(sampleX, tid.y, 0)).rgb * weight;
        totalWeight += weight;
    }
    residual /= abs(totalWeight) > 1e-6 ? totalWeight : 1.0;
    UpHorizontalResidual[tid.xy] = float4(residual, 0.0);
}

// ============================================================================
// Entry 7: CompositeToHostVertical (Catmull-Rom Y + Finalize + NetHost + View)
// ============================================================================
StructuredBuffer<float4> CompHostInput : register(t0);
Texture2D<float4> CompProxyFull : register(t1);
Texture2D<float4> CompHorizontalResidual : register(t2);
RWStructuredBuffer<float4> CompHostOutput : register(u0);

float3 ApplyViewColor(uint x, float3 orig, float3 proc) {
    float3 blended = lerp(orig, proc, OutputMix);
    if (OutputView == 1) {
        return abs(blended - orig) * 10.0;
    }
    if (OutputView == 2) {
        uint splitX = (uint)clamp(floor(SplitPosition * float(SourceExtent.x) + 0.5), 0.0, float(SourceExtent.x));
        return x < splitX ? orig : blended;
    }
    if (OutputView == 3) {
        return orig;
    }
    return blended;
}

[numthreads(8, 8, 1)]
void CompositeToHostVertical(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= SourceExtent)) return;
    uint hostY = FlipY != 0 ? (SourceExtent.y - 1 - tid.y) : tid.y;
    uint hostIdx = hostY * SourceExtent.x + tid.x;
    float4 hostSrc = CompHostInput[hostIdx];

    float3 residual = 0.0;
    if (SourceExtent.y == TargetExtent.y) {
        residual = CompHorizontalResidual.Load(int3(tid.xy, 0)).rgb;
    } else {
        float reducedPosition = (float(tid.y) + 0.5) * float(TargetExtent.y) / float(SourceExtent.y) - 0.5;
        int center = int(floor(reducedPosition));
        float totalWeight = 0.0;
        [unroll] for (int y = -1; y <= 2; ++y) {
            float weight = CatmullRom(reducedPosition - float(center + y));
            int sampleY = clamp(center + y, 0, int(TargetExtent.y) - 1);
            residual += CompHorizontalResidual.Load(int3(tid.x, sampleY, 0)).rgb * weight;
            totalWeight += weight;
        }
        residual /= abs(totalWeight) > 1e-6 ? totalWeight : 1.0;
    }

    float3 baseline = CompProxyFull.Load(int3(tid.xy, 0)).rgb;

    if (DebugView != 0) {
        float3 diag = saturate(residual);
        if (DebugView == 6) {
            float gamutScale = 1.0;
            FinalizeSDRColor(baseline + residual, gamutScale);
            diag = gamutScale.xxx;
        }
        CompHostOutput[hostIdx] = float4(diag, hostSrc.a);
        return;
    }

    float gamutScale = 1.0;
    float3 controlled = FinalizeSDRColor(baseline + residual, gamutScale);
    float3 delta = 0.0;
    if (ResidualMultiplier != 0.0 && any(controlled != baseline)) {
        float3 a = DecodeNeuralProxy(baseline);
        float3 b = DecodeNeuralProxy(controlled);
        float hdrStr = IsHdrEncoding() ? saturate(HdrTransferStrength) : 1.0;
        delta = (b - a) * hdrStr;
        delta = float3(Finite(delta.r), Finite(delta.g), Finite(delta.b));
    }

    float gain = Premultiplied != 0 ? ((isfinite(hostSrc.a) && hostSrc.a > 1e-6) ? hostSrc.a : 0.0) : 1.0;
    float3 correction = delta * gain;
    float3 proc;
    proc.r = isfinite(hostSrc.r) ? (correction.r == 0.0 ? hostSrc.r : hostSrc.r + correction.r) : 0.0;
    proc.g = isfinite(hostSrc.g) ? (correction.g == 0.0 ? hostSrc.g : hostSrc.g + correction.g) : 0.0;
    proc.b = isfinite(hostSrc.b) ? (correction.b == 0.0 ? hostSrc.b : hostSrc.b + correction.b) : 0.0;

    float3 origSafe = float3(Finite(hostSrc.r), Finite(hostSrc.g), Finite(hostSrc.b));
    float3 finalRgb = (OutputView == 0 && OutputMix == 1.0) ? proc : ApplyViewColor(tid.x, origSafe, proc);
    CompHostOutput[hostIdx] = float4(finalRgb, hostSrc.a);
}

// ============================================================================
// Entry 8: ApplyOutputView (post-TemporalGpu output view & mix)
// ============================================================================
StructuredBuffer<float4> ViewOrigInput : register(t0);
StructuredBuffer<float4> ViewProcInput : register(t1);
RWStructuredBuffer<float4> ViewHostOutput : register(u0);

[numthreads(8, 8, 1)]
void ApplyOutputView(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= SourceExtent)) return;
    uint hostY = FlipY != 0 ? (SourceExtent.y - 1 - tid.y) : tid.y;
    uint hostIdx = hostY * SourceExtent.x + tid.x;
    float4 orig = ViewOrigInput[hostIdx];
    float4 procIn = ViewProcInput[hostIdx];
    float3 origSafe = float3(Finite(orig.r), Finite(orig.g), Finite(orig.b));
    float3 procSafe;
    if (Padding0 != 0) {
        // Padding0 == 1: ViewProcInput holds TemporalGpu stabilized delta.
        float3 d = procIn.rgb;
        float3 v = orig.rgb + d;
        procSafe.r = isfinite(v.r) ? (d.r == 0.0 ? orig.r : v.r) : origSafe.r;
        procSafe.g = isfinite(v.g) ? (d.g == 0.0 ? orig.g : v.g) : origSafe.g;
        procSafe.b = isfinite(v.b) ? (d.b == 0.0 ? orig.b : v.b) : origSafe.b;
    } else {
        procSafe = float3(Finite(procIn.r), Finite(procIn.g), Finite(procIn.b));
    }
    ViewHostOutput[hostIdx] = float4(ApplyViewColor(tid.x, origSafe, procSafe), orig.a);
}

// ============================================================================
// Entry 9: HashBufferReduce (GPU fast 256-bit content fingerprint)
// ============================================================================
StructuredBuffer<float4> HashInput : register(t0);
RWByteAddressBuffer HashOut : register(u0);

groupshared uint sHash[8];

uint Mix32(uint h, uint v) {
    h ^= v;
    h *= 0x9e3779b1u;
    h ^= h >> 16;
    h *= 0x85ebca77u;
    h ^= h >> 13;
    return h;
}

[numthreads(256, 1, 1)]
void HashBufferReduce(uint3 tid : SV_DispatchThreadID, uint gIdx : SV_GroupIndex, uint3 gid : SV_GroupID) {
    if (gIdx < 8) sHash[gIdx] = 0;
    GroupMemoryBarrierWithGroupSync();

    uint total = SourceExtent.x * SourceExtent.y;
    uint idx = tid.x;
    if (idx < total) {
        float4 px = HashInput[idx];
        uint h = Mix32(idx * 2654435761u, asuint(px.r));
        h = Mix32(h, asuint(px.g));
        h = Mix32(h, asuint(px.b));
        h = Mix32(h, asuint(px.a));
        InterlockedXor(sHash[idx & 7u], h);
    }
    GroupMemoryBarrierWithGroupSync();

    if (gIdx < 8) {
        uint unused;
        HashOut.InterlockedXor(gIdx * 4u, Mix32(sHash[gIdx], gid.x * 2246822519u + gIdx), unused);
    }
}

// ============================================================================
// Entry 10: PackProxyToLinearRgba8 (TargetExtent Texture2D -> flat ABGR8 uint)
// ============================================================================
Texture2D<float4> PackProxyIn : register(t0);
RWStructuredBuffer<uint> PackLinearOut : register(u0);

[numthreads(8, 8, 1)]
void PackProxyToLinearRgba8(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= TargetExtent)) return;
    float3 c = saturate(PackProxyIn.Load(int3(tid.xy, 0)).rgb);
    uint r = (uint)clamp(floor(c.r * 255.0 + 0.5), 0.0, 255.0);
    uint g = (uint)clamp(floor(c.g * 255.0 + 0.5), 0.0, 255.0);
    uint b = (uint)clamp(floor(c.b * 255.0 + 0.5), 0.0, 255.0);
    PackLinearOut[tid.y * TargetExtent.x + tid.x] = r | (g << 8) | (b << 16) | (255u << 24);
}

// ============================================================================
// Entry 11: DensifyNvofToMotion (GPU sparse int16x2 + uint8 cost -> R16G16F)
// Reuses NeuralParams fields:
//   InputEncoding = grid (2 or 4)
//   Premultiplied = sparseW, FlipY = sparseH
//   WriteGuide    = flags (bit0=bidir, bit1=cost, bit2=writeFull, bit3=fullOnly)
// ============================================================================
StructuredBuffer<uint> NvofFwdSparse : register(t0);
StructuredBuffer<uint> NvofBwdSparse : register(t1);
StructuredBuffer<uint> NvofFwdCost : register(t2);
StructuredBuffer<uint> NvofBwdCost : register(t3);
RWTexture2D<float2> NvofMotionTex : register(u0);
RWStructuredBuffer<float2> NvofFullMotionOut : register(u1);

float2 LoadShort2(StructuredBuffer<uint> buf, int x, int y, int sw, int sh) {
    int cx = clamp(x, 0, sw - 1);
    int cy = clamp(y, 0, sh - 1);
    uint packed = buf[uint(cy) * uint(sw) + uint(cx)];
    int sx = int(packed << 16) >> 16;
    int sy = int(packed) >> 16;
    return float2(float(sx), float(sy)) / 32.0;
}

float2 SampleNvofFlow(StructuredBuffer<uint> buf, float px, float py, float grid, int sw, int sh) {
    float gx = px / grid - 0.5;
    float gy = py / grid - 0.5;
    int ix = int(floor(gx));
    int iy = int(floor(gy));
    float fx = gx - float(ix);
    float fy = gy - float(iy);
    float2 v00 = LoadShort2(buf, ix, iy, sw, sh);
    float2 v10 = LoadShort2(buf, ix + 1, iy, sw, sh);
    float2 v01 = LoadShort2(buf, ix, iy + 1, sw, sh);
    float2 v11 = LoadShort2(buf, ix + 1, iy + 1, sw, sh);
    return lerp(lerp(v00, v10, fx), lerp(v01, v11, fx), fy);
}

float LoadCostByte(StructuredBuffer<uint> buf, int x, int y, int sw, int sh) {
    int cx = clamp(x, 0, sw - 1);
    int cy = clamp(y, 0, sh - 1);
    uint idx = uint(cy) * uint(sw) + uint(cx);
    uint word = buf[idx >> 2];
    uint val = (word >> ((idx & 3u) * 8u)) & 0xFFu;
    return float(val) / 255.0;
}

float SampleNvofCost(StructuredBuffer<uint> buf, float px, float py, float grid, int sw, int sh) {
    float gx = px / grid - 0.5;
    float gy = py / grid - 0.5;
    int ix = int(floor(gx));
    int iy = int(floor(gy));
    float fx = gx - float(ix);
    float fy = gy - float(iy);
    float c00 = LoadCostByte(buf, ix, iy, sw, sh);
    float c10 = LoadCostByte(buf, ix + 1, iy, sw, sh);
    float c01 = LoadCostByte(buf, ix, iy + 1, sw, sh);
    float c11 = LoadCostByte(buf, ix + 1, iy + 1, sw, sh);
    return lerp(lerp(c00, c10, fx), lerp(c01, c11, fx), fy);
}

[numthreads(8, 8, 1)]
void DensifyNvofToMotion(uint3 tid : SV_DispatchThreadID) {
    uint flags = WriteGuide;
    bool bidir = (flags & 1u) != 0;
    bool hasCost = (flags & 2u) != 0;
    bool writeFull = (flags & 4u) != 0;
    bool fullOnly = (flags & 8u) != 0;

    uint2 dispatchExtent = fullOnly ? SourceExtent : TargetExtent;
    if (any(tid.xy >= dispatchExtent)) return;

    float grid = float(max(InputEncoding, 1u));
    int sw = int(max(Premultiplied, 1u));
    int sh = int(max(FlipY, 1u));

    float2 scaleToTarget = fullOnly ? (float2(TargetExtent) / float2(SourceExtent)) : float2(1.0, 1.0);
    float px = (float(tid.x) + 0.5) * scaleToTarget.x;
    float py = (float(tid.y) + 0.5) * scaleToTarget.y;

    float2 fwd = SampleNvofFlow(NvofFwdSparse, px, py, grid, sw, sh);
    float conf = hasCost ? (1.0 - SampleNvofCost(NvofFwdCost, px, py, grid, sw, sh)) : 0.65;
    if (bidir) {
        float rx = px + fwd.x;
        float ry = py + fwd.y;
        bool inside = rx >= 0.0 && ry >= 0.0 && rx < float(TargetExtent.x) && ry < float(TargetExtent.y);
        if (inside) {
            float2 bwd = SampleNvofFlow(NvofBwdSparse, rx, ry, grid, sw, sh);
            float fbErr = length(fwd + bwd);
            float threshold = 0.75 + 0.05 * length(fwd);
            conf *= saturate(1.0 - fbErr / threshold);
            if (hasCost) {
                conf *= (1.0 - SampleNvofCost(NvofBwdCost, rx, ry, grid, sw, sh));
            }
        } else {
            conf = 0.0;
        }
    }
    conf = saturate(conf);
    float trust = conf < 0.05 ? 0.0 : (conf < 0.15 ? (conf - 0.05) * 10.0 : 1.0);
    float2 mv = fwd * trust;
    if (!all(isfinite(mv))) mv = 0.0;

    if (!fullOnly) {
        NvofMotionTex[tid.xy] = clamp(mv, -65504.0, 65504.0);
        if (writeFull && SourceExtent.x == TargetExtent.x && SourceExtent.y == TargetExtent.y) {
            NvofFullMotionOut[tid.y * SourceExtent.x + tid.x] = clamp(mv, -65504.0, 65504.0);
        }
    } else {
        float2 mvFull = mv * (float2(SourceExtent) / float2(TargetExtent));
        NvofFullMotionOut[tid.y * SourceExtent.x + tid.x] = clamp(mvFull, -65504.0, 65504.0);
    }
}

// ============================================================================
// Entry 12: PrepareTemporalInput (HostOrig + HostCorr -> Temporal Current & Guide)
// ============================================================================
StructuredBuffer<float4> TempOrigIn : register(t0);
StructuredBuffer<float4> TempCorrIn : register(t1);
RWStructuredBuffer<float4> TempCurrentOut : register(u0);
RWStructuredBuffer<uint> TempGuideOut : register(u1);

[numthreads(8, 8, 1)]
void PrepareTemporalInput(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= SourceExtent)) return;
    uint idx = tid.y * SourceExtent.x + tid.x;
    float4 orig = TempOrigIn[idx];
    float4 corr = TempCorrIn[idx];
    float a = orig.a;
    bool valid = all(isfinite(orig.rgb)) && isfinite(a) && (Premultiplied == 0 || a > 1e-6);

    float3 delta = ResidualMultiplier == 0.0 ? float3(0.0, 0.0, 0.0) : (corr.rgb - orig.rgb);
    float3 rgb = orig.rgb;
    float3 cand = corr.rgb;
    if (Premultiplied != 0) {
        rgb = valid ? (rgb / a) : 0.0;
        cand = valid ? (cand / a) : 0.0;
    }

    float3 proxy = EncodeNeuralProxy(rgb);
    uint r = (uint)clamp(floor(proxy.r * 255.0 + 0.5), 0.0, 255.0);
    uint g = (uint)clamp(floor(proxy.g * 255.0 + 0.5), 0.0, 255.0);
    uint b = (uint)clamp(floor(proxy.b * 255.0 + 0.5), 0.0, 255.0);
    uint alpha = valid ? 255u : 0u;
    TempGuideOut[idx] = r | (g << 8) | (b << 16) | (alpha << 24);

    float observed = 1.0;
    if (Padding0 != 0) {
        float3 now = EncodeNeuralProxy(cand);
        float3 base = float3(float(r), float(g), float(b)) / 255.0;
        float3 diff = abs(now - base);
        float e = max(diff.r, max(diff.g, diff.b));
        float v = saturate((e - 0.005) / 0.015);
        observed = v * v * (3.0 - 2.0 * v);
    }
    TempCurrentOut[idx] = float4(delta, observed);
}
