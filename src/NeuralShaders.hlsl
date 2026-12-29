// SPDX-License-Identifier: GPL-3.0-only
// Unified D3D12 compute shaders for Resolve DLSS5 v0.6.0
// Synced with Magpie Experimental v0.7.2 (HDR Scheme B Log-sRGB proxy,
// white-normalized linear Oklab residual, 12-iter MapLab, 15-pow fix,
// 10x10 LDS PrepareResidual tiling, 100% direct composite fast path,
// Catmull-Rom HDR anti-ringing, and CopyMotionTexToBuffer for Laminar).

#pragma warning(disable: 3577)

static const uint NEURAL_FLAG_ADD_DELTA_MODE     = 1u << 0;
static const uint NEURAL_FLAG_IS_FLOW_PLUS       = 1u << 1;
static const uint NEURAL_FLAG_DIRECT_COMPOSITE   = 1u << 2;
static const uint NEURAL_FLAG_HDR_PROXY_RESIDUAL = 1u << 3;
static const uint NEURAL_FLAG_NVOF_BIDIR         = 1u << 4;
static const uint NEURAL_FLAG_NVOF_HAS_COST      = 1u << 5;
static const uint NEURAL_FLAG_NVOF_WRITE_FULL    = 1u << 6;
static const uint NEURAL_FLAG_NVOF_FULL_ONLY     = 1u << 7;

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
    uint DebugView;           // 0=Off, 1..7 = Magpie DiagnosticView
    uint OutputView;          // 0=Processed, 1=Difference x10, 2=Split View, 3=Original
    float OutputMix;

    float SplitPosition;      // 0..1
    uint HasConfidence;       // 1 = InputConfidence buffer valid in DownsampleGuidance
    uint HasMotion;           // 1 = InputMotion buffer valid in DownsampleGuidance
    uint Flags;               // Explicit NEURAL_FLAG_* bitmask

    float HdrPeakScale;       // clamp((PeakNits / max(RefWhite, 1)) * PaperWhiteScale, 1, 125)
    float HdrLogPeakDenom;    // log(1 + HdrPeakScale / HdrShoulder)
    float HdrInvLogPeakDenom; // 1 / HdrLogPeakDenom
    float HdrHiEnd;           // max(1.05, cbrt(HdrPeakScale))
};

// --- Color space helpers (matching ColorPipeline.cpp & Magpie 0.7.2) ---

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

float EncodeSrgbScalar(float v) {
    v = saturate(v);
    return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(max(v, 0.0), 1.0 / 2.4) - 0.055;
}

float DecodeSrgbScalar(float v) {
    v = saturate(v);
    return v <= 0.04045 ? v / 12.92 : pow(max((v + 0.055) / 1.055, 0.0), 2.4);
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

// --- Magpie 0.7.2 HDR Scheme B Log-sRGB Proxy ---

float3 EncodeProxyNormalized(float3 normLinear) {
    float peak = max(HdrPeakScale, 1.0);
    static const float shoulder = 1.0;
    float logDenom = HdrLogPeakDenom > 0.0 ? HdrLogPeakDenom : log(1.0 + peak / shoulder);
    float invLogDenom = HdrInvLogPeakDenom > 0.0 ? HdrInvLogPeakDenom : (logDenom > 0.0 ? rcp(logDenom) : 0.0);
    float3 safe = float3(Finite(normLinear.r), Finite(normLinear.g), Finite(normLinear.b));
    float3 clamped = clamp(safe, 0.0, peak);
    float3 mapped = saturate(log(1.0 + clamped / shoulder) * invLogDenom);
    return float3(EncodeSrgbScalar(mapped.r), EncodeSrgbScalar(mapped.g), EncodeSrgbScalar(mapped.b));
}

float3 DecodeProxyNormalized(float3 proxy) {
    float peak = max(HdrPeakScale, 1.0);
    static const float shoulder = 1.0;
    float logDenom = HdrLogPeakDenom > 0.0 ? HdrLogPeakDenom : log(1.0 + peak / shoulder);
    float3 safe = float3(Finite(proxy.r), Finite(proxy.g), Finite(proxy.b));
    float3 mapped = float3(DecodeSrgbScalar(safe.r), DecodeSrgbScalar(safe.g), DecodeSrgbScalar(safe.b));
    float3 normLinear = shoulder * (exp(mapped * logDenom) - 1.0);
    return clamp(normLinear, 0.0, peak);
}

float3 EncodeNeuralProxy(float3 host) {
    float3 result = 0.0;
    if (InputEncoding == 0 || InputEncoding == 1) {
        result = saturate(float3(Finite(host.r), Finite(host.g), Finite(host.b)));
    } else {
        float3 x = HostLinear(host);
        if (IsHdrEncoding()) {
            result = EncodeProxyNormalized(x * PaperWhiteScale);
        } else {
            x = EncodeRGB(x);
            result = saturate(float3(Finite(x.r), Finite(x.g), Finite(x.b)));
        }
    }
    return result;
}

float3 DecodeNeuralProxy(float3 x) {
    x = saturate(float3(Finite(x.r), Finite(x.g), Finite(x.b)));
    float3 result = x;
    if (InputEncoding != 0 && InputEncoding != 1) {
        if (IsHdrEncoding()) {
            x = DecodeProxyNormalized(x) / max(PaperWhiteScale, 1e-6);
        } else {
            x = DecodeRGB(x);
        }
        result = HostEncoded(x);
    }
    return result;
}

float3 EncodeTemporalGuide(float3 host) {
    float3 result = 0.0;
    if (!IsHdrEncoding()) {
        result = EncodeNeuralProxy(host);
    } else {
        float3 w = HostLinear(host);
        float3 g = w / (1.0 + abs(w));
        result = saturate(float3(Finite(g.r), Finite(g.g), Finite(g.b)));
    }
    return result;
}

// --- Oklab & SDR gamut mapping (Magpie 0.7.2, 12-iteration bisection) ---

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
        [loop] for (int k = 0; k < 12; ++k) {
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
    float3 result = 0.0;
    if (!all(isfinite(color))) {
        scale = 0.0;
    } else if (all(color >= 0.0) && all(color <= 1.0)) {
        result = color;
    } else {
        result = MapLab(RGBToLab(color), scale);
    }
    return result;
}

// --- Shared Host Backfill & Output View Helpers ---

float3 ApplyViewColor(uint x, float3 orig, float3 proc) {
    float3 blended = lerp(orig, proc, OutputMix);
    float3 result = blended;
    if (OutputView == 1) {
        result = abs(blended - orig) * 10.0;
    } else if (OutputView == 2) {
        uint splitX = (uint)clamp(floor(SplitPosition * float(SourceExtent.x) + 0.5), 0.0, float(SourceExtent.x));
        result = x < splitX ? orig : blended;
    } else if (OutputView == 3) {
        result = orig;
    }
    return result;
}

float3 ApplyHdrDeltaToHost(float4 hostSrc, float3 deltaWorking) {
    deltaWorking = float3(Finite(deltaWorking.r), Finite(deltaWorking.g), Finite(deltaWorking.b));
    float3 proc = float3(Finite(hostSrc.r), Finite(hostSrc.g), Finite(hostSrc.b));
    float gain = Premultiplied != 0 ? ((isfinite(hostSrc.a) && hostSrc.a > 1e-6) ? hostSrc.a : 0.0) : 1.0;
    if (ResidualMultiplier != 0.0 && any(deltaWorking != 0.0) && gain != 0.0) {
        float3 correction;
        if (InputEncoding == 2) {
            correction = deltaWorking * gain;
        } else if (InputEncoding == 6) {
            correction = To2020(deltaWorking) * gain;
        } else {
            float3 unpremult = Premultiplied != 0 ? (hostSrc.rgb / hostSrc.a) : hostSrc.rgb;
            float3 working = HostLinear(unpremult);
            float3 updatedHost = HostEncoded(working + deltaWorking);
            float3 safeUnpremult = float3(Finite(unpremult.r), Finite(unpremult.g), Finite(unpremult.b));
            correction = (updatedHost - safeUnpremult) * gain;
        }
        proc.r = isfinite(hostSrc.r) ? (correction.r == 0.0 ? hostSrc.r : hostSrc.r + correction.r) : 0.0;
        proc.g = isfinite(hostSrc.g) ? (correction.g == 0.0 ? hostSrc.g : hostSrc.g + correction.g) : 0.0;
        proc.b = isfinite(hostSrc.b) ? (correction.b == 0.0 ? hostSrc.b : hostSrc.b + correction.b) : 0.0;
    }
    return proc;
}

float3 ApplySdrControlledToHost(float4 hostSrc, float3 baseline, float3 unboundedControlled) {
    float gamutScale = 1.0;
    float3 controlled = FinalizeSDRColor(unboundedControlled, gamutScale);
    float3 delta = 0.0;
    if (ResidualMultiplier != 0.0 && any(controlled != baseline)) {
        float3 a = DecodeNeuralProxy(baseline);
        float3 b = DecodeNeuralProxy(controlled);
        delta = b - a;
        delta = float3(Finite(delta.r), Finite(delta.g), Finite(delta.b));
    }
    float gain = Premultiplied != 0 ? ((isfinite(hostSrc.a) && hostSrc.a > 1e-6) ? hostSrc.a : 0.0) : 1.0;
    float3 correction = delta * gain;
    float3 proc;
    proc.r = isfinite(hostSrc.r) ? (correction.r == 0.0 ? hostSrc.r : hostSrc.r + correction.r) : 0.0;
    proc.g = isfinite(hostSrc.g) ? (correction.g == 0.0 ? hostSrc.g : hostSrc.g + correction.g) : 0.0;
    proc.b = isfinite(hostSrc.b) ? (correction.b == 0.0 ? hostSrc.b : hostSrc.b + correction.b) : 0.0;
    return proc;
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
        float3 guideVal = IsHdrEncoding() ? EncodeTemporalGuide(rgb) : proxy;
        uint r = (uint)clamp(floor(guideVal.r * 255.0 + 0.5), 0.0, 255.0);
        uint g = (uint)clamp(floor(guideVal.g * 255.0 + 0.5), 0.0, 255.0);
        uint b = (uint)clamp(floor(guideVal.b * 255.0 + 0.5), 0.0, 255.0);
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
    float result = 1.0;
    if (abs(x) >= 1e-5) {
        float px = x * 3.14159265358979323846;
        result = sin(px) / px;
    }
    return result;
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
// Entry 5: PrepareResidual (Magpie 0.7.2 HDR Scheme B + 10x10 LDS + 100% Direct)
// ============================================================================
Texture2D<float4> ReducedColor : register(t0);
Texture2D<float4> ReducedDenoised : register(t1);
StructuredBuffer<float4> PrepHostInput : register(t2);
RWTexture2D<float4> ControlledResidual : register(u0);
RWStructuredBuffer<float4> PrepHostOutput : register(u1);

groupshared float3 DetailTileColor[100];
groupshared float3 DetailTileDenoised[100];

float3 DetailToLab(float3 c, bool isHdr) {
    return LinearToLab(isHdr ? c : DecodeRGB(c));
}

float3 DetailFromLab(float3 lab, bool isHdr) {
    float3 lin = LabToLinear(lab);
    return isHdr ? lin : EncodeRGB(lin);
}

float3 DetailGuide(float3 c, bool isHdr) {
    return isHdr ? (c / (1.0 + abs(c))) : c;
}

float3 ResidualZones(float lightness, bool isHdr) {
    float shadow = 1.0 - smoothstep(0.08, 0.35, lightness);
    float hiStart = isHdr ? 0.85 : 0.72;
    float hiEnd = isHdr ? (HdrHiEnd > 0.0 ? HdrHiEnd : max(1.05, pow(max(HdrPeakScale, 1.0), 1.0 / 3.0))) : 0.98;
    float highlight = smoothstep(hiStart, hiEnd, lightness);
    return float3(shadow, max(1.0 - shadow - highlight, 0.0), highlight);
}

float3 ApplyOklabControls(float3 original, float3 denoised, bool isHdr, out float4 metrics) {
    metrics = float4(0.0, 1.0, 1.0, 1.0);
    float3 residual = denoised - original;
    float3 result = original;
    if (any(residual != 0.0)) {
        float3 o = DetailToLab(original, isHdr);
        float3 d = DetailToLab(original + residual, isHdr) - o;
        float lScale = isHdr ? max(o.x, 1.0) : 1.0;
        d.x = (min(d.x, 0.0) * ShadowStructureMultiplier + max(d.x, 0.0) * ReflectionGlowMultiplier) * ResidualLightness;
        float3 zones = ResidualZones(o.x, isHdr);
        d.x *= 1.0 + (MidtoneStrength - 1.0) * zones.y;
        d.yz *= ResidualSaturation;
        if (HueProtection > 0.0) {
            float c = length(o.yz);
            float weight = HueProtection * smoothstep(0.0, 0.02 * lScale, c);
            float2 n = o.yz / max(c, 1e-12);
            float2 target = o.yz + d.yz;
            float2 protectedColor = n * max(dot(target, n), 0.0);
            d.yz = lerp(target, protectedColor, weight) - o.yz;
        }
        d.yz *= 1.0 - saturate(ChromaProtection);
        float dark = DarkProtection * zones.x;
        float bright = HighlightProtection * zones.z;
        [branch] if (HighlightProtection > 0.0 && zones.z > 0.0) {
            float peakRgb = isHdr ? max(HdrPeakScale, 1.0) : 1.0;
            float3 outward = max(DetailFromLab(o + d, isHdr) - original, 0.0);
            float3 denom = max(peakRgb - original, 1e-4);
            float headroom = max(outward.r / denom.r, max(outward.g / denom.g, outward.b / denom.b));
            bright *= lerp(0.5, 1.0, smoothstep(0.0, 0.02 * lScale, d.x));
            bright = max(bright, HighlightProtection * zones.z * smoothstep(0.5, 2.0, headroom));
        }
        metrics.y = (1.0 - dark) * (1.0 - bright);
        d *= metrics.y;
        float knee = 0.04 * lScale;
        float magnitude = length(d);
        float excess = max(magnitude - knee, 0.0);
        float compressed = knee + excess / (1.0 + excess / (0.12 * lScale));
        metrics.z = magnitude <= knee ? 1.0 : lerp(1.0, compressed / max(magnitude, 1e-12), LocalCompression);
        d *= metrics.z;
        metrics.x = d.x;
        result = DetailFromLab(o + d, isHdr);
    }
    return result;
}

float3 ControlledColor(uint2 local, float3 o, float3 n, bool isHdr, out float4 metrics) {
    metrics = float4(0.0, 1.0, 1.0, 1.0);
    float3 result = 0.0;
    if (!all(isfinite(o))) {
        result = 0.0;
    } else if (!all(isfinite(n))) {
        result = o;
    } else {
        float3 residual = n - o;
        if (ResidualMultiplier == 0.0 || all(residual == 0.0)) {
            result = o;
        } else {
            if (LowFrequencyGain != 1.0 || DetailGain != 1.0) {
                float3 low = 0.0;
                float mass = 0.0;
                float3 guidedO = DetailGuide(o, isHdr);
                [unroll] for (int y = -1; y <= 1; ++y) {
                    [unroll] for (int x = -1; x <= 1; ++x) {
                        uint tileIdx = uint(int(local.y) + 1 + y) * 10u + uint(int(local.x) + 1 + x);
                        float3 guide = DetailTileColor[tileIdx];
                        float3 tileRes = DetailTileDenoised[tileIdx];
                        if (!all(isfinite(guide)) || !all(isfinite(tileRes))) continue;
                        float3 diff = DetailGuide(guide, isHdr) - guidedO;
                        float spatial = (x == 0 ? 2.0 : 1.0) * (y == 0 ? 2.0 : 1.0);
                        float weight = spatial * exp(-dot(diff, diff) / 0.005);
                        low += (tileRes - guide) * weight;
                        mass += weight;
                    }
                }
                low /= max(mass, 1e-12);
                residual = LowFrequencyGain * low + DetailGain * (residual - low);
                n = o + residual;
            }
            bool zeroAfterScale = false;
            if (ResidualMultiplier != 1.0) {
                residual *= ResidualMultiplier;
                if (all(residual == 0.0)) {
                    zeroAfterScale = true;
                } else {
                    n = o + residual;
                }
            }
            if (zeroAfterScale) {
                result = o;
            } else if (ResidualSaturation == 1.0 && ResidualLightness == 1.0 &&
                       ShadowStructureMultiplier == 1.0 && ReflectionGlowMultiplier == 1.0 &&
                       MidtoneStrength == 1.0 && HueProtection == 0.0 && DarkProtection == 0.0 &&
                       HighlightProtection == 0.0 && ChromaProtection == 0.0 &&
                       LocalCompression == 0.0 && DebugView == 0) {
                // Neutral Oklab fast path ("15-pow trap" fix)
                result = n;
            } else {
                result = ApplyOklabControls(o, n, isHdr, metrics);
            }
        }
    }
    return result;
}

void LoadDetailTileSample(uint idx, int2 tileOrigin, bool isHdr) {
    uint ty = idx / 10u;
    uint tx = idx % 10u;
    int2 q = clamp(tileOrigin + int2(tx, ty), int2(0, 0), int2(TargetExtent) - 1);
    float3 o = ReducedColor.Load(int3(q, 0)).rgb;
    float3 n = ReducedDenoised.Load(int3(q, 0)).rgb;
    if (isHdr) {
        o = DecodeProxyNormalized(o);
        n = DecodeProxyNormalized(n);
    }
    DetailTileColor[idx] = o;
    DetailTileDenoised[idx] = n;
}

[numthreads(8, 8, 1)]
void PrepareResidual(uint3 tid : SV_DispatchThreadID, uint3 group : SV_GroupID,
                     uint3 gtid : SV_GroupThreadID, uint lane : SV_GroupIndex) {
    bool isHdr = IsHdrEncoding();
    bool useTile = (LowFrequencyGain != 1.0 || DetailGain != 1.0) && ResidualMultiplier != 0.0;
    if (useTile) {
        int2 tileOrigin = int2(group.xy * 8u) - 1;
        LoadDetailTileSample(lane, tileOrigin, isHdr);
        if (lane < 36u) LoadDetailTileSample(lane + 64u, tileOrigin, isHdr);
        GroupMemoryBarrierWithGroupSync();
    }
    if (any(tid.xy >= TargetExtent)) return;
    int2 p = int2(tid.xy);
    uint2 local = gtid.xy;

    if (isHdr) {
        float3 rawO = ReducedColor.Load(int3(p, 0)).rgb;
        float3 rawN = ReducedDenoised.Load(int3(p, 0)).rgb;
        bool zeroChange = (ResidualMultiplier <= 0.0) || all(rawN == rawO);
        bool hdrProxyResidual = (Flags & NEURAL_FLAG_HDR_PROXY_RESIDUAL) != 0;
        bool neutralControls =
            LowFrequencyGain == 1.0 && DetailGain == 1.0 && ResidualMultiplier == 1.0 &&
            ResidualSaturation == 1.0 && ResidualLightness == 1.0 &&
            ShadowStructureMultiplier == 1.0 && ReflectionGlowMultiplier == 1.0 &&
            MidtoneStrength == 1.0 && HueProtection == 0.0 && ChromaProtection == 0.0 &&
            DarkProtection == 0.0 && HighlightProtection == 0.0 && LocalCompression == 0.0;

        if (hdrProxyResidual && (DebugView == 0 || DebugView == 6) && (zeroChange || neutralControls)) {
            float3 deltaProxy = 0.0;
            if (!zeroChange) {
                float3 safeRawO = saturate(float3(Finite(rawO.r), Finite(rawO.g), Finite(rawO.b)));
                float3 safeRawN = float3(
                    isfinite(rawN.r) ? saturate(rawN.r) : safeRawO.r,
                    isfinite(rawN.g) ? saturate(rawN.g) : safeRawO.g,
                    isfinite(rawN.b) ? saturate(rawN.b) : safeRawO.b);
                deltaProxy = safeRawN - safeRawO;
            }
            ControlledResidual[p] = float4(deltaProxy, 0.0);
            return;
        }

        uint centerIdx = (local.y + 1u) * 10u + (local.x + 1u);
        float3 origNorm = useTile ? DetailTileColor[centerIdx] : DecodeProxyNormalized(rawO);
        float3 denoisedNorm = useTile ? DetailTileDenoised[centerIdx] : DecodeProxyNormalized(rawN);
        float4 metrics = float4(0.0, 1.0, 1.0, 1.0);
        float3 controlledNorm = zeroChange ? origNorm : ControlledColor(local, origNorm, denoisedNorm, true, metrics);
        float3 residualNorm = zeroChange ? 0.0 : (controlledNorm - origNorm);

        if ((Flags & NEURAL_FLAG_DIRECT_COMPOSITE) != 0 && DebugView == 0) {
            uint hostY = FlipY != 0 ? (SourceExtent.y - 1u - tid.y) : tid.y;
            uint hostIdx = hostY * SourceExtent.x + tid.x;
            float4 hostSrc = PrepHostInput[hostIdx];
            float3 deltaWorking = zeroChange
                                      ? 0.0
                                      : ((residualNorm / max(PaperWhiteScale, 1e-6)) * saturate(HdrTransferStrength));
            float3 proc = ApplyHdrDeltaToHost(hostSrc, deltaWorking);
            float3 origSafe = float3(Finite(hostSrc.r), Finite(hostSrc.g), Finite(hostSrc.b));
            float3 finalRgb = (OutputView == 0 && OutputMix == 1.0) ? proc : ApplyViewColor(tid.x, origSafe, proc);
            PrepHostOutput[hostIdx] = float4(finalRgb, hostSrc.a);
            return;
        }

        if (hdrProxyResidual && (DebugView == 0 || DebugView == 6)) {
            float3 safeRawO = saturate(float3(Finite(rawO.r), Finite(rawO.g), Finite(rawO.b)));
            float3 deltaProxy = zeroChange ? 0.0 : (EncodeProxyNormalized(controlledNorm) - safeRawO);
            ControlledResidual[p] = float4(deltaProxy, 0.0);
            return;
        }

        if (DebugView != 0 && DebugView != 6) {
            float3 raw = denoisedNorm - origNorm;
            float diagScale = max(1.0, max(origNorm.r, max(origNorm.g, origNorm.b)));
            float3 diagColor = origNorm;
            if (DebugView == 1) diagColor = saturate(0.5 + (raw / diagScale) * 4.0);
            else if (DebugView == 2) diagColor = saturate(0.5 + (residualNorm / diagScale) * 4.0);
            else if (DebugView == 3) diagColor = saturate(0.5 + metrics.x * 4.0);
            else if (DebugView == 4) diagColor = saturate(length((DetailToLab(origNorm + residualNorm, true) - DetailToLab(origNorm, true)).yz) * 4.0);
            else if (DebugView == 5) diagColor = metrics.y;
            else if (DebugView == 7) diagColor = metrics.z;
            ControlledResidual[p] = float4(diagColor, 0.0);
            return;
        }

        float3 deltaWorking = zeroChange
                                  ? 0.0
                                  : ((residualNorm / max(PaperWhiteScale, 1e-6)) * saturate(HdrTransferStrength));
        ControlledResidual[p] = float4(clamp(all(isfinite(deltaWorking)) ? deltaWorking : 0.0, -65504.0, 65504.0), 0.0);
        return;
    }

    // SDR path
    uint centerIdx = (local.y + 1u) * 10u + (local.x + 1u);
    float3 o = useTile ? DetailTileColor[centerIdx] : ReducedColor.Load(int3(p, 0)).rgb;
    float3 n = useTile ? DetailTileDenoised[centerIdx] : ReducedDenoised.Load(int3(p, 0)).rgb;
    float4 metrics;
    float3 color = ControlledColor(local, o, n, false, metrics);
    if (!all(isfinite(o))) o = 0.0;

    if ((Flags & NEURAL_FLAG_DIRECT_COMPOSITE) != 0 && DebugView == 0) {
        uint hostY = FlipY != 0 ? (SourceExtent.y - 1u - tid.y) : tid.y;
        uint hostIdx = hostY * SourceExtent.x + tid.x;
        float4 hostSrc = PrepHostInput[hostIdx];
        float3 proc = ApplySdrControlledToHost(hostSrc, o, color);
        float3 origSafe = float3(Finite(hostSrc.r), Finite(hostSrc.g), Finite(hostSrc.b));
        float3 finalRgb = (OutputView == 0 && OutputMix == 1.0) ? proc : ApplyViewColor(tid.x, origSafe, proc);
        PrepHostOutput[hostIdx] = float4(finalRgb, hostSrc.a);
        return;
    }

    float3 residual = color - o;
    if (DebugView != 0 && DebugView != 6) {
        float3 raw = n - o;
        if (DebugView == 1) color = saturate(0.5 + raw * 4.0);
        else if (DebugView == 2) color = saturate(0.5 + residual * 4.0);
        else if (DebugView == 3) color = saturate(0.5 + metrics.x * 4.0);
        else if (DebugView == 4) color = saturate(length((DetailToLab(o + residual, false) - DetailToLab(o, false)).yz) * 4.0);
        else if (DebugView == 5) color = metrics.y;
        else if (DebugView == 7) color = metrics.z;
    }
    ControlledResidual[p] = float4((DebugView != 0 && DebugView != 6) ? color : residual, 0.0);
}

// ============================================================================
// Entry 6: UpsampleResidualHorizontal (Catmull-Rom 4-tap + HDR anti-ringing)
// ============================================================================
Texture2D<float4> UpInputResidual : register(t0);
RWTexture2D<float4> UpHorizontalResidual : register(u0);

float CatmullRom(float x) {
    x = abs(x);
    float w = 0.0;
    if (x < 1.0) {
        w = ((1.5 * x - 2.5) * x) * x + 1.0;
    } else if (x < 2.0) {
        w = ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;
    }
    return w;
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
    float3 minTap = 65504.0;
    float3 maxTap = -65504.0;
    float totalWeight = 0.0;
    [unroll] for (int x = -1; x <= 2; ++x) {
        float weight = CatmullRom(reducedPosition - float(center + x));
        int sampleX = clamp(center + x, 0, int(TargetExtent.x) - 1);
        float3 tap = UpInputResidual.Load(int3(sampleX, tid.y, 0)).rgb;
        minTap = min(minTap, tap);
        maxTap = max(maxTap, tap);
        residual += tap * weight;
        totalWeight += weight;
    }
    residual /= abs(totalWeight) > 1e-6 ? totalWeight : 1.0;
    if (IsHdrEncoding()) residual = clamp(residual, minTap, maxTap);
    UpHorizontalResidual[tid.xy] = float4(residual, 0.0);
}

// ============================================================================
// Entry 7: CompositeToHostVertical (Catmull-Rom Y + HDR anti-ringing + Backfill)
// ============================================================================
StructuredBuffer<float4> CompHostInput : register(t0);
Texture2D<float4> CompProxyFull : register(t1);
Texture2D<float4> CompHorizontalResidual : register(t2);
RWStructuredBuffer<float4> CompHostOutput : register(u0);

[numthreads(8, 8, 1)]
void CompositeToHostVertical(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= SourceExtent)) return;
    uint hostY = FlipY != 0 ? (SourceExtent.y - 1 - tid.y) : tid.y;
    uint hostIdx = hostY * SourceExtent.x + tid.x;
    float4 hostSrc = CompHostInput[hostIdx];
    bool isHdr = IsHdrEncoding();

    float3 residual = 0.0;
    if (SourceExtent.y == TargetExtent.y) {
        residual = CompHorizontalResidual.Load(int3(tid.xy, 0)).rgb;
    } else {
        float reducedPosition = (float(tid.y) + 0.5) * float(TargetExtent.y) / float(SourceExtent.y) - 0.5;
        int center = int(floor(reducedPosition));
        float3 minTap = 65504.0;
        float3 maxTap = -65504.0;
        float totalWeight = 0.0;
        [unroll] for (int y = -1; y <= 2; ++y) {
            float weight = CatmullRom(reducedPosition - float(center + y));
            int sampleY = clamp(center + y, 0, int(TargetExtent.y) - 1);
            float3 tap = CompHorizontalResidual.Load(int3(tid.x, sampleY, 0)).rgb;
            minTap = min(minTap, tap);
            maxTap = max(maxTap, tap);
            residual += tap * weight;
            totalWeight += weight;
        }
        residual /= abs(totalWeight) > 1e-6 ? totalWeight : 1.0;
        if (isHdr) residual = clamp(residual, minTap, maxTap);
    }

    float3 baseline = CompProxyFull.Load(int3(tid.xy, 0)).rgb;

    if (isHdr) {
        if (DebugView != 0 && DebugView != 6) {
            CompHostOutput[hostIdx] = float4(saturate(residual), hostSrc.a);
            return;
        }
        float3 deltaWorking = all(isfinite(residual)) ? residual : 0.0;
        if ((Flags & NEURAL_FLAG_HDR_PROXY_RESIDUAL) != 0) {
            float3 safeRes = all(isfinite(residual)) ? residual : 0.0;
            if (ResidualMultiplier <= 0.0 || all(safeRes == 0.0)) {
                deltaWorking = 0.0;
            } else {
                float3 baseProxy = saturate(float3(Finite(baseline.r), Finite(baseline.g), Finite(baseline.b)));
                float3 targetProxy = saturate(baseProxy + safeRes);
                float3 baseNorm = DecodeProxyNormalized(baseProxy);
                float3 targetNorm = DecodeProxyNormalized(targetProxy);
                deltaWorking = ((targetNorm - baseNorm) / max(PaperWhiteScale, 1e-6)) * saturate(HdrTransferStrength);
            }
        }
        if (DebugView == 6) {
            float3 unpremult = Premultiplied != 0
                                   ? ((isfinite(hostSrc.a) && hostSrc.a > 1e-6) ? (hostSrc.rgb / hostSrc.a) : 0.0)
                                   : hostSrc.rgb;
            float3 candidateNorm = (HostLinear(unpremult) + deltaWorking) * PaperWhiteScale;
            float peak = max(HdrPeakScale, 1.0);
            bool inRange = all(isfinite(candidateNorm)) && all(candidateNorm >= 0.0) && all(candidateNorm <= peak);
            float3 diag = inRange ? float3(1.0, 1.0, 1.0) : float3(0.5, 0.5, 0.5);
            CompHostOutput[hostIdx] = float4(diag, hostSrc.a);
            return;
        }
        float3 proc = ApplyHdrDeltaToHost(hostSrc, deltaWorking);
        float3 origSafe = float3(Finite(hostSrc.r), Finite(hostSrc.g), Finite(hostSrc.b));
        float3 finalRgb = (OutputView == 0 && OutputMix == 1.0) ? proc : ApplyViewColor(tid.x, origSafe, proc);
        CompHostOutput[hostIdx] = float4(finalRgb, hostSrc.a);
        return;
    }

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

    float3 proc = ApplySdrControlledToHost(hostSrc, baseline, baseline + residual);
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
    if ((Flags & NEURAL_FLAG_ADD_DELTA_MODE) != 0) {
        // ViewProcInput holds TemporalGpu stabilized delta.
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
//   Flags         = NEURAL_FLAG_NVOF_* bits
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
    bool bidir = (Flags & NEURAL_FLAG_NVOF_BIDIR) != 0;
    bool hasCost = (Flags & NEURAL_FLAG_NVOF_HAS_COST) != 0;
    bool writeFull = (Flags & NEURAL_FLAG_NVOF_WRITE_FULL) != 0;
    bool fullOnly = (Flags & NEURAL_FLAG_NVOF_FULL_ONLY) != 0;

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

    float3 guideVal = EncodeTemporalGuide(rgb);
    uint r = (uint)clamp(floor(guideVal.r * 255.0 + 0.5), 0.0, 255.0);
    uint g = (uint)clamp(floor(guideVal.g * 255.0 + 0.5), 0.0, 255.0);
    uint b = (uint)clamp(floor(guideVal.b * 255.0 + 0.5), 0.0, 255.0);
    uint alpha = valid ? 255u : 0u;
    TempGuideOut[idx] = r | (g << 8) | (b << 16) | (alpha << 24);

    float observed = 1.0;
    if ((Flags & NEURAL_FLAG_IS_FLOW_PLUS) != 0) {
        float3 now = EncodeTemporalGuide(cand);
        float3 base = float3(float(r), float(g), float(b)) / 255.0;
        float3 diff = abs(now - base);
        float e = max(diff.r, max(diff.g, diff.b));
        float v = saturate((e - 0.005) / 0.015);
        observed = v * v * (3.0 - 2.0 * v);
    }
    TempCurrentOut[idx] = float4(delta, observed);
}

// ============================================================================
// Entry 13: CopyMotionTexToBuffer (Laminar Texture2D<float2> -> TemporalGpu buffer)
// ============================================================================
Texture2D<float2> CopyMotionInTex : register(t0);
RWStructuredBuffer<float2> CopyMotionOutBuf : register(u0);

[numthreads(8, 8, 1)]
void CopyMotionTexToBuffer(uint3 tid : SV_DispatchThreadID) {
    if (any(tid.xy >= SourceExtent)) return;
    float2 mv;
    if (TargetExtent.x == SourceExtent.x && TargetExtent.y == SourceExtent.y) {
        mv = CopyMotionInTex.Load(int3(tid.xy, 0));
    } else {
        float2 srcPos = (float2(tid.xy) + 0.5) * float2(TargetExtent) / float2(SourceExtent) - 0.5;
        int2 i0 = int2(floor(srcPos));
        float2 f = srcPos - float2(i0);
        int2 maxCoord = int2(TargetExtent) - 1;
        int2 c00 = clamp(i0, int2(0, 0), maxCoord);
        int2 c10 = clamp(i0 + int2(1, 0), int2(0, 0), maxCoord);
        int2 c01 = clamp(i0 + int2(0, 1), int2(0, 0), maxCoord);
        int2 c11 = clamp(i0 + int2(1, 1), int2(0, 0), maxCoord);
        float2 v00 = CopyMotionInTex.Load(int3(c00, 0));
        float2 v10 = CopyMotionInTex.Load(int3(c10, 0));
        float2 v01 = CopyMotionInTex.Load(int3(c01, 0));
        float2 v11 = CopyMotionInTex.Load(int3(c11, 0));
        if (!all(isfinite(v00))) v00 = 0.0;
        if (!all(isfinite(v10))) v10 = 0.0;
        if (!all(isfinite(v01))) v01 = 0.0;
        if (!all(isfinite(v11))) v11 = 0.0;
        mv = lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);
        mv *= float2(SourceExtent) / float2(TargetExtent);
    }
    if (!all(isfinite(mv))) mv = 0.0;
    CopyMotionOutBuf[tid.y * SourceExtent.x + tid.x] = clamp(mv, -65504.0, 65504.0);
}
