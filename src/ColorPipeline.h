// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "Feature18Parameters.h"

namespace resolve_dlss5 {
using Rgb = std::array<float, 3>;
using Rgba8 = std::array<std::uint8_t, 4>;
struct ControlMetrics {
    float deltaL = 0, deltaC = 0, protection = 1, compression = 1, gamut = 1;
};
struct HdrProxyParams {
    float peakScale = 1.0f;
    float shoulder = 1.0f;
    float logPeakDenom = 0.69314718f;
    float invLogPeakDenom = 1.44269504f;
    float hiEnd = 1.05f;
};
// CPU reference is also the CPU OFX fallback bridge. RGB math is unassociated.
// The host base and alpha never pass through the neural codec.
HdrProxyParams computeHdrProxyParams(const Feature18Settings& settings) noexcept;
Rgb encodeNeuralProxy(Rgb host, const Feature18Settings& settings) noexcept;
Rgb decodeNeuralProxy(Rgb proxy, const Feature18Settings& settings) noexcept;
Rgb encodeTemporalGuide(Rgb host, const Feature18Settings& settings) noexcept;
Rgba8 quantizeNeuralProxy(Rgb proxy) noexcept;
Rgb unpackProxy(Rgba8 pixel) noexcept;
Rgb finalizeSdrColor(Rgb color, float* gamutScale = nullptr) noexcept;
Rgb controlProxy(Rgb original, Rgb neural, const DetailSettings& settings,
                 ControlMetrics* metrics = nullptr) noexcept;
Rgb diagnosticPixel(Rgb original, Rgb rawNeural, Rgb controlled, const ControlMetrics& metrics,
                    DiagnosticView view) noexcept;
Rgb netHostCorrection(Rgb baseline, Rgb controlled, const Feature18Settings& settings) noexcept;
void controlFrame(std::span<const Rgba8> baseline, std::span<const Rgba8> neural, int width,
                  int height, const DetailSettings& settings, std::vector<Rgb>& controlled,
                  std::vector<ControlMetrics>* metrics = nullptr);
bool validColorSettings(const Feature18Settings& settings) noexcept;
void compositeProxyFrame(std::span<const float> original, std::span<const float> neural, int width,
                         int height, const Feature18Settings& settings, std::vector<float>& output);
}  // namespace resolve_dlss5
