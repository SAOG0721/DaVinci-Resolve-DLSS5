// SPDX-License-Identifier: GPL-3.0-only
#include "TimelineProcessor.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <stdexcept>

#include "FastHash.h"
#include "FrameGuidanceCache.h"
#include "ParallelRows.h"

namespace resolve_dlss5 {
TimelineProcessor::TimelineProcessor(std::size_t budget) : budget_(budget) {}
TimelineProcessor::Signature TimelineProcessor::signature(double time, const CpuFrame& frame) {
    if (!std::isfinite(time) || frame.width <= 0 || frame.height <= 0 || frame.width > 16384 ||
        frame.height > 16384 ||
        frame.pixels.size() != static_cast<std::size_t>(frame.width) * frame.height * 4)
        throw std::invalid_argument("Current frame has an invalid time or extent");
    Signature value;
    value.time = time;
    value.width = frame.width;
    value.height = frame.height;
    value.settings = frame.settings;
    value.flow = activeFlowSettings(frame.flow);
    // Final correction controls do not alter the neural proxy or its history.
    value.settings.detail = {};
    value.settings.hdrTransferStrength = 1;
    for (int i = std::max(0, value.settings.passCount - 1); i < 2; ++i)
        value.settings.additionalPasses[i] = {};

    const auto srcHash = fastHashSpan(std::span<const float>(frame.pixels));
    std::copy(srcHash.begin(), srcHash.end(), value.digest.begin());

    if (!frame.referencePixels.empty() && frame.referencePixels.size() != frame.pixels.size())
        throw std::invalid_argument("Invalid optical flow reference image");
    if (!frame.motion.empty() &&
        frame.motion.size() != static_cast<std::size_t>(frame.width) * frame.height * 2)
        throw std::invalid_argument("Invalid dense external motion extent");
    if (!frame.referencePixels.empty()) {
        const auto refHash = fastHashSpan(std::span<const float>(frame.referencePixels));
        std::copy(refHash.begin(), refHash.end(), value.digest.begin() + 32);
    }
    if (!frame.motion.empty()) {
        const auto motHash = fastHashSpan(std::span<const float>(frame.motion));
        std::copy(motHash.begin(), motHash.end(), value.digest.begin() + 64);
    }
    return value;
}
void TimelineProcessor::invalidate() {
    committed_.reset();
    cached_.reset();
    stats_.cachedBytes = 0;
}
TimelineProcessor::Output TimelineProcessor::render(double time, const CpuFrame& frame,
                                                    const Evaluate& evaluate, const Reset& reset,
                                                    const std::function<bool()>& abort,
                                                    TimelineDomain domain, double frameStep) {
    try {
        if (abort && abort()) throw std::runtime_error("Streaming render cancelled");
        if (!std::isfinite(frameStep) || frameStep <= 0)
            throw std::invalid_argument("Invalid streaming frame step");
        const Signature current = signature(time, frame);
        ++stats_.inputChecks;
        const bool sameDomain = committed_ && domain == domain_ && frameStep == frameStep_;
        if (sameDomain && cached_ && current == *committed_) {
            ++stats_.cacheHits;
            return cached_;
        }
        const bool continuous =
            sameDomain && std::abs(time - committed_->time - frameStep) <= 1e-6 &&
            current.width == committed_->width && current.height == committed_->height &&
            current.settings == committed_->settings && current.flow == committed_->flow &&
            (frame.referencePixels.empty() ||
             std::equal(current.digest.begin() + 32, current.digest.begin() + 64,
                        committed_->digest.begin()));
        const bool resetHistory = !continuous;
        if (resetHistory) ++stats_.historyResets;
        auto result = std::make_shared<std::vector<float>>(evaluate(frame, resetHistory));
        ++stats_.evaluatedFrames;
        if (result->size() != frame.pixels.size())
            throw std::runtime_error("Incomplete neural frame output");
        {
            std::atomic<bool> nonFinite{false};
            const float* data = result->data();
            const std::size_t rowFloats = static_cast<std::size_t>(frame.width) * 4;
            const std::size_t pixels = static_cast<std::size_t>(frame.width) * frame.height;
            parallelRows(frame.height, pixels, [&](int y) noexcept {
                if (nonFinite.load(std::memory_order_relaxed)) return;
                const float* row = data + static_cast<std::size_t>(y) * rowFloats;
                for (std::size_t i = 0; i < rowFloats; ++i) {
                    if (!std::isfinite(row[i])) {
                        nonFinite.store(true, std::memory_order_relaxed);
                        return;
                    }
                }
            });
            if (nonFinite.load(std::memory_order_relaxed))
                throw std::runtime_error("Non-finite neural frame output");
        }
        if (abort && abort()) throw std::runtime_error("Streaming render cancelled");
        committed_ = current;
        domain_ = domain;
        frameStep_ = frameStep;
        const std::size_t bytes = result->size() * sizeof(float);
        cached_ = bytes <= budget_ ? result : Output{};
        stats_.cachedBytes = cached_ ? bytes : 0;
        return result;
    } catch (...) {
        invalidate();
        if (reset) reset();
        throw;
    }
}
}  // namespace resolve_dlss5
