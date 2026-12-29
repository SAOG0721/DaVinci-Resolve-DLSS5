// SPDX-License-Identifier: GPL-3.0-only

#include "ResolveDlss5Plugin.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include "AntiFlicker.h"
#include "ColorPipeline.h"
#include "CudaD3D12Bridge.h"
#include "Feature18Parameters.h"
#include "Feature18Runtime.h"
#include "FrameGuidanceCache.h"
#include "NeuralGpuPipeline.h"
#include "OpticalFlow.h"
#include "ParallelRows.h"
#include "TemporalGpu.h"
#include "TimelineProcessor.h"
#include "ofxDrawSuite.h"
#include "ofxGPURender.h"
#include "ofxImageEffectExt.h"
#include "ofxsInteract.h"
#include "ofxsSupportPrivate.h"

namespace {

constexpr char kPluginName[] = "DLSS Neural Video Experimental";
constexpr char kPluginGrouping[] = "DLSS Experimental";
constexpr char kPluginDescription[] =
    "Resolve DLSS5 " RESOLVE_DLSS5_VERSION
    ". SDR/HDR neural video filter powered by DLSSNR (Magpie 0.7.2 parity) with "
    "GPU-accelerated Oklab/frequency/protection controls, manual inference scaling (25-100%), "
    "1-3 independent NR passes, CUDA-D3D12 zero-copy bridge, interactive Split View overlay, "
    "Project Laminar v0.5.0 / NVOF / AMDOF motion guidance, and temporal anti-flicker.";
constexpr char kPluginIdentifier[] = "com.saog.resolve.dlss5";
constexpr int kPluginVersionMajor = 0;
constexpr int kPluginVersionMinor = 6;

// Primary visible parameter IDs
constexpr char kParamColorSpace[] = "nrColorSpace";
constexpr char kParamModelPreset[] = "nrModelPreset";
constexpr char kParamResidualStrength[] = "nrResidualStrength";
constexpr char kParamOutputMix[] = "nrOutputMix";
constexpr char kParamApplyMagpie072Preset[] = "nrApplyMagpie072Preset";

constexpr char kParamResidualChroma[] = "nrResidualChroma";
constexpr char kParamResidualLightness[] = "nrResidualLightness";
constexpr char kParamMidtone[] = "nrMidtone";
constexpr char kParamDarkening[] = "nrDarkening";
constexpr char kParamBrightening[] = "nrBrightening";

constexpr char kParamChromaProtection[] = "nrChromaProtection";
constexpr char kParamHueProtection[] = "nrHueProtection";
constexpr char kParamDarkProtection[] = "nrDarkProtection";
constexpr char kParamHighlightProtection[] = "nrHighlightProtection";
constexpr char kParamCompression[] = "nrCompression";
constexpr char kParamLowFrequency[] = "nrLowFrequency";
constexpr char kParamHighFrequency[] = "nrHighFrequency";

constexpr char kParamPassCount[] = "nrPassCount";
constexpr char kParamInferenceScale[] = "nrInferenceScale";
constexpr char kParamStyle[] = "nrStyle";
constexpr char kParamIntensity[] = "nrIntensity";
constexpr char kParamLocalTone[] = "nrLocalTone";
constexpr char kParamLocalStructure[] = "nrLocalStructure";
constexpr char kParamSkinStructure[] = "nrSkinStructure";
constexpr char kParamAutoMask[] = "nrAutoMask";
constexpr char kParamUiCorrection[] = "nrUiCorrection";

constexpr char kParamReferenceWhite[] = "nrReferenceWhite";
constexpr char kParamPeakNits[] = "nrPeakNits";
constexpr char kParamPaperWhite[] = "nrPaperWhiteScale";
constexpr char kParamHdrTransfer[] = "nrHdrTransferStrength";

constexpr char kParamFlowMethod[] = "nrOpticalFlowMethod";
constexpr char kParamAmdQuality[] = "nrAmdFlowQuality";
constexpr char kParamNvidiaQuality[] = "nrNvidiaFlowQuality";
constexpr char kParamLaminarQuality[] = "nrLaminarFlowQuality";
constexpr char kParamExternalMotion[] = "nrExternalMotion";
constexpr char kParamExternalWarning[] = "nrExternalMotionWarning";
constexpr char kParamExternalX[] = "nrExternalXChannel";
constexpr char kParamExternalY[] = "nrExternalYChannel";
constexpr char kParamExternalUnits[] = "nrExternalUnits";
constexpr char kParamExternalYUp[] = "nrExternalYUp";
constexpr char kParamExternalScaleX[] = "nrExternalScaleX";
constexpr char kParamExternalScaleY[] = "nrExternalScaleY";

constexpr char kParamAfMode[] = "nrAntiFlickerMode";
constexpr char kParamAfFlow[] = "nrTemporalFlowMethod";
constexpr char kParamAfStrength[] = "nrAntiFlickerStrength";
constexpr char kParamAfResponse[] = "nrAntiFlickerResponse";
constexpr char kParamAfFrameRate[] = "nrAntiFlickerFrameRate";

constexpr char kParamOutputView[] = "nrOutputView";
constexpr char kParamSplitPosition[] = "nrSplitPosition";
constexpr char kParamDiagnosticView[] = "nrDiagnosticView";
constexpr char kParamPremultiplied[] = "nrPremultiplied";
constexpr char kParamRuntimeStatus[] = "nrRuntimeStatus";
constexpr char kParamEnabled[] = "nrEnabled";
constexpr char kParamReset[] = "nrReset";

// Legacy secret compatibility parameter IDs (Option A)
constexpr char kParamLegacyInputEncoding[] = "nrInputEncoding";
constexpr char kParamLegacyPreset[] = "nrPreset";
constexpr char kParamLegacyAdvanced[] = "nrShowAdvanced";
constexpr char kParamLegacyMotionStatus[] = "nrMotionStatus";
constexpr char kParamLegacyGuidanceMode[] = "nrGuidanceMode";
constexpr char kParamLegacyDepthConvention[] = "nrDepthConvention";
constexpr char kParamLegacyMotionScaleX[] = "nrMotionScaleX";
constexpr char kParamLegacyMotionScaleY[] = "nrMotionScaleY";
constexpr char kParamLegacyGuidanceFlag[] = "nrShowLegacyGuidance";

constexpr char kMotionClip[] = "MotionVectors";

constexpr bool kSupportsTiles = false;
constexpr bool kSupportsMultiResolution = false;
constexpr bool kSupportsMultipleClipPars = false;

enum class OutputView : int {
    Processed = 0,
    DifferenceX10 = 1,
    SplitView = 2,
    Original = 3,
};

// Map clean 6-option nrColorSpace -> internal InputEncoding enum
resolve_dlss5::InputEncoding colorSpaceToEncoding(int cs) noexcept {
    switch (cs) {
        case 1:
            return resolve_dlss5::InputEncoding::SdrRec709;
        case 2:
            return resolve_dlss5::InputEncoding::Pq;
        case 3:
            return resolve_dlss5::InputEncoding::Hlg;
        case 4:
            return resolve_dlss5::InputEncoding::LinearScRgb;
        case 5:
            return resolve_dlss5::InputEncoding::LinearRec2020;
        case 0:
        default:
            return resolve_dlss5::InputEncoding::SdrSrgb;
    }
}

bool isHdrEncoding(resolve_dlss5::InputEncoding e) noexcept {
    return e == resolve_dlss5::InputEncoding::Pq || e == resolve_dlss5::InputEncoding::Hlg ||
           e == resolve_dlss5::InputEncoding::LinearScRgb ||
           e == resolve_dlss5::InputEncoding::LinearRec2020;
}

bool isLaminarFlow(resolve_dlss5::FlowMethod m) noexcept {
    return m == resolve_dlss5::FlowMethod::LaminarDis ||
           m == resolve_dlss5::FlowMethod::LaminarCpmLk;
}

bool isZeroCopyGpuFlow(resolve_dlss5::FlowMethod m) noexcept {
    return m == resolve_dlss5::FlowMethod::Nvidia || isLaminarFlow(m);
}

int activeFlowQualityFor(const resolve_dlss5::FlowSettings& f) noexcept {
    switch (f.method) {
        case resolve_dlss5::FlowMethod::Amd:
            return f.amdQuality;
        case resolve_dlss5::FlowMethod::Nvidia:
            return f.nvidiaQuality;
        case resolve_dlss5::FlowMethod::LaminarDis:
        case resolve_dlss5::FlowMethod::LaminarCpmLk:
            return f.laminarQuality;
        case resolve_dlss5::FlowMethod::None:
        default:
            return 0;
    }
}

class ResolveDlss5Plugin final : public OFX::ImageEffect {
   public:
    ResolveDlss5Plugin(OfxImageEffectHandle handle, OFX::ContextEnum context)
        : OFX::ImageEffect(handle),
          context_(context),
          destinationClip_(fetchClip(kOfxImageEffectOutputClipName)),
          sourceClip_(fetchClip(kOfxImageEffectSimpleSourceClipName)),
          motionClip_(fetchClip(kMotionClip)),
          colorSpace_(fetchChoiceParam(kParamColorSpace)),
          modelPreset_(fetchChoiceParam(kParamModelPreset)),
          residualStrength_(fetchDoubleParam(kParamResidualStrength)),
          outputMix_(fetchDoubleParam(kParamOutputMix)),
          enabled_(fetchBooleanParam(kParamEnabled)),
          uiCorrection_(fetchBooleanParam(kParamUiCorrection)),
          style_(fetchChoiceParam(kParamStyle)),
          intensity_(fetchDoubleParam(kParamIntensity)),
          localTone_(fetchDoubleParam(kParamLocalTone)),
          localStructure_(fetchDoubleParam(kParamLocalStructure)),
          skinStructure_(fetchDoubleParam(kParamSkinStructure)),
          autoMask_(fetchBooleanParam(kParamAutoMask)),
          paperWhite_(fetchDoubleParam(kParamPaperWhite)),
          hdrTransfer_(fetchDoubleParam(kParamHdrTransfer)),
          outputView_(fetchChoiceParam(kParamOutputView)),
          splitPosition_(fetchDoubleParam(kParamSplitPosition)),
          diagnosticView_(fetchChoiceParam(kParamDiagnosticView)),
          premultiplied_(fetchBooleanParam(kParamPremultiplied)),
          runtimeStatus_(fetchStringParam(kParamRuntimeStatus)),
          reset_(fetchPushButtonParam(kParamReset)),
          legacyInputEncoding_(fetchChoiceParam(kParamLegacyInputEncoding)),
          runtime_(std::make_unique<resolve_dlss5::Feature18Runtime>()),
          cudaBridge_(std::make_unique<resolve_dlss5::CudaD3D12Bridge>()) {
        detectResolvePage();
        refreshParameterVisibility(false, 0.0);
        updateRuntimeStatusLabel();
        resolve_dlss5::writeDiagnosticLog("OFX effect instance created (page=" + resolvePage_ +
                                          ", fusionUi=" + (isFusionContext() ? "1" : "0") + ")");
    }

    ~ResolveDlss5Plugin() override {
        cudaBridge_.reset();
        resolve_dlss5::writeDiagnosticLog("OFX effect instance destroyed");
    }

    bool isFusionContext() const noexcept {
        if (!resolvePage_.empty()) {
            return resolvePage_ == "Fusion";
        }
        return context_ == OFX::eContextGeneral;
    }

    void render(const OFX::RenderArguments& arguments) override {
        std::scoped_lock lock(stateMutex_);
        const bool preview = arguments.interactiveRenderStatus || sequenceInteractive_;
        renderStage_ = "render-arguments";
        renderBounds_ = {};
        renderOutputBounds_ = {};
        lastTemporalFps_ = 0;
        frameRateSource_ = "unused";
        try {
            renderFrame(arguments, preview);
            clearRuntimeMessage();
        } catch (const std::exception& error) {
            const auto* suite = dynamic_cast<const OFX::Exception::Suite*>(&error);
            const int status = suite ? suite->status() : kOfxStatFailed;
            reportRuntimeError(arguments, preview, status, error.what());
            resetAfterFailure();
            if (preview && copyPreviewSource(arguments)) return;
            OFX::throwSuiteStatusException(status);
        } catch (...) {
            reportRuntimeError(arguments, preview, kOfxStatFailed, "Unknown render exception");
            resetAfterFailure();
            OFX::throwSuiteStatusException(kOfxStatFailed);
        }
    }

    void renderFrame(const OFX::RenderArguments& arguments, bool preview) {
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        const auto milliseconds = [](auto begin, auto end) {
            return std::chrono::duration<double, std::milli>(end - begin).count();
        };
        if (arguments.isEnabledOpenCLRender || arguments.isEnabledMetalRender) {
            renderStage_ = "host-gpu-opencl-metal-unsupported";
            throw OFX::Exception::Suite(kOfxStatErrUnsupported);
        }

        renderStage_ = "fetch-output";
        std::unique_ptr<OFX::Image> destination(destinationClip_->fetchImage(arguments.time));
        renderStage_ = "fetch-source";
        std::unique_ptr<OFX::Image> source(sourceClip_->fetchImage(arguments.time));
        renderStage_ = "image-format";
        validateImage(destination.get());
        validateImage(source.get());
        const auto bounds = source->getBounds();
        const auto out = destination->getBounds();
        const auto window = arguments.renderWindow;
        renderBounds_ = bounds;
        renderOutputBounds_ = out;
        renderStage_ = "render-window";
        if (window.x2 < window.x1 || window.y2 < window.y1 || window.x1 < out.x1 ||
            window.x2 > out.x2 || window.y1 < out.y1 || window.y2 > out.y2 ||
            window.x1 < bounds.x1 || window.x2 > bounds.x2 || window.y1 < bounds.y1 ||
            window.y2 > bounds.y2)
            OFX::throwSuiteStatusException(kOfxStatErrImageFormat);
        if (window.x1 == window.x2 || window.y1 == window.y2) return;
        const auto fetched = Clock::now();
        const int width = bounds.x2 - bounds.x1, height = bounds.y2 - bounds.y1;

        renderStage_ = "parameters";
        auto settings = settingsAt(arguments.time);
        const auto temporal = antiFlickerAt(arguments.time);
        const bool clipPremult = source->getPreMultiplication() == OFX::eImagePreMultiplied;
        settings.premultiplied = clipPremult || premultiplied_->getValueAtTime(arguments.time);

        const double mix = std::clamp(outputMix_->getValueAtTime(arguments.time), 0.0, 1.0);
        int view = 0;
        outputView_->getValueAtTime(arguments.time, view);
        const float splitPos =
            static_cast<float>(std::clamp(splitPosition_->getValueAtTime(arguments.time), 0.0, 1.0));
        const bool diagActive = settings.detail.diagnosticView != resolve_dlss5::DiagnosticView::Off;
        const bool passthrough =
            !settings.enabled || view == static_cast<int>(OutputView::Original) ||
            (!diagActive && view == static_cast<int>(OutputView::Processed) &&
             (mix == 0.0 || settings.detail.strength == 0.0f));

        // --- Fast Path: Resolve CUDA <-> D3D12 Zero-CPU-Copy GPU Bridge ---
        if (arguments.isEnabledCudaRender) {
            const auto flow = flowAt(arguments.time);
            const bool afActive = !diagActive &&
                                  temporal.mode != resolve_dlss5::AntiFlickerMode::Off &&
                                  temporal.strength > 0.0f;
            const bool fullFrameWindow = (window.x1 == bounds.x1 && window.y1 == bounds.y1 &&
                                          window.x2 == bounds.x2 && window.y2 == bounds.y2 &&
                                          out.x1 == bounds.x1 && out.y1 == bounds.y1 &&
                                          out.x2 == bounds.x2 && out.y2 == bounds.y2);
            const CUstream stream = static_cast<CUstream>(arguments.pCudaStream);
            const auto srcDev = reinterpret_cast<CUdeviceptr>(source->getPixelData());
            const auto dstDev = reinterpret_cast<CUdeviceptr>(destination->getPixelData());

            if (passthrough) {
                CUDA_MEMCPY2D copy{};
                copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                copy.srcDevice = srcDev;
                copy.srcXInBytes = static_cast<std::size_t>(window.x1 - bounds.x1) * 16ULL;
                copy.srcY = static_cast<std::size_t>(window.y1 - bounds.y1);
                copy.srcPitch = static_cast<std::size_t>(source->getRowBytes());
                copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
                copy.dstDevice = dstDev;
                copy.dstXInBytes = static_cast<std::size_t>(window.x1 - out.x1) * 16ULL;
                copy.dstY = static_cast<std::size_t>(window.y1 - out.y1);
                copy.dstPitch = static_cast<std::size_t>(destination->getRowBytes());
                copy.WidthInBytes = static_cast<std::size_t>(window.x2 - window.x1) * 16ULL;
                copy.Height = static_cast<std::size_t>(window.y2 - window.y1);
                if (source->getRowBytes() >= 0 && destination->getRowBytes() >= 0 &&
                    cuMemcpy2DAsync(&copy, stream) == CUDA_SUCCESS) {
                    return;
                }
            }

            // Use direct zero-copy GPU bridge for full-frame Flow=None, NVOF, Laminar, and GPU AF!
            const auto demand = demandedFlowAt(arguments.time);
            const bool gpuFlowActive = isZeroCopyGpuFlow(demand.method);
            const bool canUseZeroCopyGpu =
                fullFrameWindow && !flow.external &&
                (demand.method == resolve_dlss5::FlowMethod::None || gpuFlowActive);
            if (canUseZeroCopyGpu) {
                if (resetRequested_) {
                    timeline_.invalidate();
                    runtime_->reset();
                    cudaBridge_->reset();
                    flow_.reset();
                    guidance_.invalidate();
                    sharedMotion_.reset();
                    antiFlicker_.invalidate();
                    gpuTemporal_.reset();
                    lastCudaTimeValid_ = false;
                    lastGpuTemporalValid_ = false;
                    resetRequested_ = false;
                }
                const double step =
                    demand.method != resolve_dlss5::FlowMethod::None
                        ? 1.0
                        : (preview ? 1.0 : sequenceFrameStep_);
                const bool sameFrame =
                    lastCudaTimeValid_ && std::abs(arguments.time - lastCudaTime_) < 1e-6;
                const bool sequential =
                    lastCudaTimeValid_ && std::abs(arguments.time - lastCudaTime_ - step) < 1e-6;
                const bool resetHistory = !sameFrame && !sequential;

                const double refTime =
                    gpuFlowActive ? referenceTime(arguments.time) : arguments.time;
                const bool hasPrevFrame = (gpuFlowActive && refTime != arguments.time);
                const int activeFlowQuality = activeFlowQualityFor(demand);

                resolve_dlss5::GpuFrameCacheKey cacheKey{};
                cacheKey.valid = true;
                cacheKey.time = arguments.time;
                try {
                    cacheKey.uniqueId = source->getUniqueIdentifier();
                } catch (...) {
                    cacheKey.uniqueId.clear();
                }
                cacheKey.width = width;
                cacheKey.height = height;
                cacheKey.flowMethod = static_cast<int>(demand.method);
                cacheKey.flowQuality = activeFlowQuality;
                cacheKey.hasRef = hasPrevFrame;

                const bool willHitCache =
                    cacheKey.valid &&
                    runtime_->canHitGpuPassCache(cacheKey, settings, resetHistory);

                std::unique_ptr<OFX::Image> refImage;
                resolve_dlss5::CudaBridgeNvofRequest nvofReq{};
                if (gpuFlowActive && !willHitCache) {
                    nvofReq.enabled = true;
                    nvofReq.opticalFlow =
                        demand.method == resolve_dlss5::FlowMethod::Nvidia ? &flow_ : nullptr;
                    nvofReq.method = demand.method;
                    nvofReq.quality = demand.nvidiaQuality;
                    nvofReq.laminarQuality = demand.laminarQuality;
                    nvofReq.hasPrevFrame = hasPrevFrame;
                    nvofReq.time = arguments.time;
                    nvofReq.frameStep = step;
                    if (hasPrevFrame &&
                        !cudaBridge_->canReusePrevProxy(arguments.time, step, width, height,
                                                        settings, resetHistory, demand.method,
                                                        activeFlowQuality)) {
                        renderStage_ = "fetch-cuda-reference";
                        refImage.reset(sourceClip_->fetchImage(refTime));
                        validateImage(refImage.get());
                        const auto rb = refImage->getBounds();
                        if (rb.x1 == bounds.x1 && rb.x2 == bounds.x2 && rb.y1 == bounds.y1 &&
                            rb.y2 == bounds.y2 && refImage->getRowBytes() >= width * 16) {
                            nvofReq.refPtr = reinterpret_cast<CUdeviceptr>(refImage->getPixelData());
                            nvofReq.refRowBytes = refImage->getRowBytes();
                        }
                    }
                }

                const GpuTemporalEncodingKey currentTempEnc{
                    settings.inputEncoding, settings.paperWhiteScale, settings.referenceWhiteNits,
                    settings.peakNits,      settings.premultiplied,   settings.hdrTransferStrength};

                resolve_dlss5::GpuTemporalInput gpuTemp{};
                bool afGpuReady = false;
                if (afActive) {
                    const double fps = temporalFrameRate();
                    const double par = source->getPixelAspectRatio();
                    if (fps > 0 && std::isfinite(par) && par > 0) {
                        if (!runtime_->deviceForPostprocessing()) runtime_->ensureDevice();
                        if (auto* dev = runtime_->deviceForPostprocessing()) {
                            if (!gpuTemporal_ || gpuTemporal_->device() != dev) {
                                gpuTemporal_ = std::make_shared<resolve_dlss5::TemporalGpu>(
                                    dev, runtime_->resourcePool());
                                lastGpuTemporalValid_ = false;
                            }
                            const bool sameTemporalState =
                                lastGpuTemporalValid_ && !resetHistory &&
                                lastGpuTemporalWidth_ == width &&
                                lastGpuTemporalHeight_ == height &&
                                lastGpuTemporalSettings_ == temporal &&
                                lastGpuTemporalDetail_ == settings.detail &&
                                lastGpuTemporalEncoding_ == currentTempEnc;
                            const bool afSameFrameReuse =
                                sameTemporalState && sameFrame && willHitCache &&
                                std::abs(arguments.time - lastGpuTemporalTime_) < 1e-6 &&
                                lastGpuTemporalUniqueId_ == cacheKey.uniqueId &&
                                lastGpuTemporalFlowMethod_ == demand.method &&
                                lastGpuTemporalFlowQuality_ == activeFlowQuality;
                            const double dt =
                                lastGpuTemporalValid_ ? (arguments.time - lastGpuTemporalTime_) / fps
                                                      : 0.0;
                            const bool afContinuous =
                                sameTemporalState && !afSameFrameReuse && dt > 0 &&
                                std::abs(arguments.time - lastGpuTemporalTime_ - step) < 1e-6 &&
                                (!resolve_dlss5::needsTemporalMotion(temporal.mode) ||
                                 (hasPrevFrame && std::abs(step - 1.0) < 1e-6));
                            const float afWeight =
                                afContinuous ? static_cast<float>(
                                                   std::exp(-dt / temporal.responseSeconds))
                                             : 0.0f;
                            auto tempGpuPtr = gpuTemporal_;
                            gpuTemp.enabled = true;
                            gpuTemp.isFlowPlus =
                                (temporal.mode == resolve_dlss5::AntiFlickerMode::FlowPlus);
                            gpuTemp.needsMotion = resolve_dlss5::needsTemporalMotion(temporal.mode);
                            gpuTemp.reuseLastDelta = afSameFrameReuse;
                            gpuTemp.recordCallback =
                                [tempGpuPtr, width, height, temporal, afWeight, dt, afContinuous](
                                    ID3D12GraphicsCommandList* cmd, ID3D12Resource* currentDeltaBuf,
                                    ID3D12Resource* guideBuf, ID3D12Resource* fullMotionBuf,
                                    ID3D12Resource* deltaOutBuf, ID3D12Fence* fence,
                                    std::uint64_t fenceValue) {
                                    tempGpuPtr->recordGpu(cmd, width, height, temporal,
                                                          currentDeltaBuf, guideBuf, fullMotionBuf,
                                                          deltaOutBuf, afWeight, dt, !afContinuous,
                                                          fence, fenceValue);
                                };
                            afGpuReady = true;
                            temporalWarning_.clear();
                        }
                    } else {
                        lastGpuTemporalValid_ = false;
                        temporalWarning(
                            "Anti-flicker needs a valid media frame rate/pixel aspect ratio. "
                            "Set Frame Rate Override in Motion & Anti-flicker when the host omits it.");
                    }
                } else if (!diagActive) {
                    lastGpuTemporalValid_ = false;
                    temporalWarning_.clear();
                }

                resolve_dlss5::NeuralPostOptions postOpts;
                postOpts.outputView = view;
                postOpts.outputMix = static_cast<float>(mix);
                postOpts.splitPosition = splitPos;
                postOpts.flipY = true;
                postOpts.writeGuide = false;

                renderStage_ = "cuda-gpu-bridge";
                resolve_dlss5::RuntimeTimings nrTimings;
                if (cudaBridge_->process(
                        *runtime_, stream, srcDev, source->getRowBytes(), dstDev,
                        destination->getRowBytes(), width, height, settings, postOpts, resetHistory,
                        nullptr, nullptr, &nrTimings,
                        nvofReq.enabled ? &nvofReq : nullptr,
                        afGpuReady ? &gpuTemp : nullptr,
                        cacheKey.valid ? &cacheKey : nullptr)) {
                    lastCudaTime_ = arguments.time;
                    lastCudaTimeValid_ = true;
                    if (afGpuReady) {
                        lastGpuTemporalTime_ = arguments.time;
                        lastGpuTemporalUniqueId_ = cacheKey.uniqueId;
                        lastGpuTemporalWidth_ = width;
                        lastGpuTemporalHeight_ = height;
                        lastGpuTemporalSettings_ = temporal;
                        lastGpuTemporalDetail_ = settings.detail;
                        lastGpuTemporalEncoding_ = currentTempEnc;
                        lastGpuTemporalFlowMethod_ = demand.method;
                        lastGpuTemporalFlowQuality_ = activeFlowQuality;
                        lastGpuTemporalValid_ = true;
                    }
                    ++renderCount_;
                    const auto end = Clock::now();
                    if (renderCount_ <= 3 || end - lastTimingLog_ >= std::chrono::seconds(1)) {
                        lastTimingLog_ = end;
                        const char* flowTag =
                            !nvofReq.enabled
                                ? "off"
                                : (nvofReq.method == resolve_dlss5::FlowMethod::LaminarDis
                                       ? "laminar-dis"
                                       : (nvofReq.method == resolve_dlss5::FlowMethod::LaminarCpmLk
                                              ? "laminar-cpmlk"
                                              : "nvof"));
                        resolve_dlss5::writeDiagnosticLog(
                            "CUDA-D3D12 zero-copy render ms: time=" +
                            std::to_string(arguments.time) + ", size=" + std::to_string(width) +
                            "x" + std::to_string(height) + ", scale=" +
                            std::to_string(settings.inferenceScalePercent) +
                            "%, flow=" + flowTag +
                            ", af=" + (afGpuReady ? "gpu" : "off") +
                            ", cache=" + (nrTimings.passCacheHit ? "hit" : "miss") +
                            ", total=" + std::to_string(milliseconds(start, end)) +
                            ", nr-submit=" + std::to_string(nrTimings.submitWaitMs));
                    }
                    return;
                }
            }

            // If CUDA is enabled and AMD flow / External MV / partial window / bridge fallback:
            // stage CUDA <-> CPU cleanly using persistent staging vectors to avoid per-frame
            // OS page faults.
            renderStage_ = "cuda-stage-in";
            copyOfxImageToHost(*source, bounds, true, stream, stagingSrc_);
            stagingDst_.resize(stagingSrc_.size());
            processCpuFrame(arguments, preview, source.get(), bounds, width, height, settings,
                            temporal, mix, view, splitPos, diagActive, passthrough, stagingSrc_,
                            stagingDst_, start, fetched, true, stream);
            renderStage_ = "cuda-stage-out";
            if (destination->getRowBytes() >= 0) {
                CUDA_MEMCPY2D copy{};
                copy.srcMemoryType = CU_MEMORYTYPE_HOST;
                copy.srcHost = stagingDst_.data();
                copy.srcXInBytes = static_cast<std::size_t>(window.x1 - bounds.x1) * 16ULL;
                copy.srcY = static_cast<std::size_t>(window.y1 - bounds.y1);
                copy.srcPitch = static_cast<std::size_t>(width) * 16ULL;
                copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
                copy.dstDevice = dstDev;
                copy.dstXInBytes = static_cast<std::size_t>(window.x1 - out.x1) * 16ULL;
                copy.dstY = static_cast<std::size_t>(window.y1 - out.y1);
                copy.dstPitch = static_cast<std::size_t>(destination->getRowBytes());
                copy.WidthInBytes = static_cast<std::size_t>(window.x2 - window.x1) * 16ULL;
                copy.Height = static_cast<std::size_t>(window.y2 - window.y1);
                if (cuMemcpy2DAsync(&copy, stream) != CUDA_SUCCESS ||
                    cuStreamSynchronize(stream) != CUDA_SUCCESS) {
                    throw OFX::Exception::Suite(kOfxStatFailed);
                }
            } else {
                const std::size_t rowBytes = static_cast<std::size_t>(window.x2 - window.x1) * 16ULL;
                for (int y = window.y1; y < window.y2; ++y) {
                    const float* srcRow =
                        stagingDst_.data() +
                        (static_cast<std::size_t>(y - bounds.y1) * width + (window.x1 - bounds.x1)) *
                            4;
                    const auto dstRow =
                        reinterpret_cast<CUdeviceptr>(destination->getPixelAddress(window.x1, y));
                    if (!dstRow || cuMemcpyHtoDAsync(dstRow, srcRow, rowBytes, stream) != CUDA_SUCCESS) {
                        throw OFX::Exception::Suite(kOfxStatFailed);
                    }
                }
                if (cuStreamSynchronize(stream) != CUDA_SUCCESS) {
                    throw OFX::Exception::Suite(kOfxStatFailed);
                }
            }
            return;
        }

        // --- Standard CPU-facing OFX Path (GPU-accelerated inside Feature18Runtime) ---
        lastCudaTimeValid_ = false;
        std::vector<float> cpuDst;
        bool processed = false;
        if (!passthrough) {
            renderStage_ = "pack-source";
            auto current = packedFrame(*source, arguments.time, bounds, false, nullptr);
            cpuDst.resize(current.pixels.size());
            processCpuFrame(arguments, preview, source.get(), bounds, width, height, settings,
                            temporal, mix, view, splitPos, diagActive, false, current.pixels,
                            cpuDst, start, fetched, false, nullptr);
            processed = true;
        } else {
            antiFlicker_.setGpuDevice(nullptr);
            antiFlicker_.invalidate();
        }

        renderStage_ = "write-output";
        for (int y = window.y1; y < window.y2; ++y) {
            if (abort()) OFX::throwSuiteStatusException(kOfxStatFailed);
            const float* row =
                processed
                    ? cpuDst.data() +
                          (static_cast<size_t>(y - bounds.y1) * width + window.x1 - bounds.x1) * 4
                    : static_cast<const float*>(source->getPixelAddress(window.x1, y));
            auto* dst = static_cast<float*>(destination->getPixelAddress(window.x1, y));
            if (!row || !dst) OFX::throwSuiteStatusException(kOfxStatErrImageFormat);
            std::memcpy(dst, row, static_cast<size_t>(window.x2 - window.x1) * 16);
        }
    }

    void processCpuFrame(const OFX::RenderArguments& arguments, bool preview,
                         const OFX::Image* source, OfxRectI bounds, int width, int height,
                         const resolve_dlss5::Feature18Settings& settings,
                         const resolve_dlss5::AntiFlickerSettings& temporal, double mix, int view,
                         float splitPos, bool diagActive, bool passthrough,
                         const std::vector<float>& sourcePixels, std::vector<float>& outPixels,
                         std::chrono::steady_clock::time_point start,
                         std::chrono::steady_clock::time_point fetched, bool isCuda,
                         CUstream cudaStream) {
        using Clock = std::chrono::steady_clock;
        const auto milliseconds = [](auto begin, auto end) {
            return std::chrono::duration<double, std::milli>(end - begin).count();
        };
        if (passthrough) {
            outPixels = sourcePixels;
            antiFlicker_.setGpuDevice(nullptr);
            antiFlicker_.invalidate();
            return;
        }
        if (resetRequested_) {
            timeline_.invalidate();
            runtime_->reset();
            cudaBridge_->reset();
            flow_.reset();
            guidance_.invalidate();
            sharedMotion_.reset();
            antiFlicker_.invalidate();
            resetRequested_ = false;
        }

        resolve_dlss5::CpuFrame current;
        current.width = width;
        current.height = height;
        current.pixels = sourcePixels;
        current.settings = settings;
        current.settings.detail = {};
        current.settings.hdrTransferStrength = 1.0f;
        current.flow = flowAt(arguments.time);

        const auto demand = demandedFlowAt(arguments.time);
        std::vector<float> temporalReference;
        if (current.flow.external) {
            renderStage_ = "external-motion";
            if (!motionClip_->isConnected())
                throw std::runtime_error(
                    "External motion input is enabled but MotionVectors is not connected");
            std::unique_ptr<OFX::Image> external(motionClip_->fetchImage(arguments.time));
            validateImage(external.get());
            if (std::abs(external->getPixelAspectRatio() - source->getPixelAspectRatio()) > 1e-6)
                throw std::runtime_error("External motion and source pixel aspect ratios differ");
            const auto packed = packedFrame(*external, arguments.time, bounds, isCuda, cudaStream);
            current.motion =
                resolve_dlss5::adaptExternalMotion(packed.pixels, width, height, current.flow);
        } else if (demand.method != resolve_dlss5::FlowMethod::None) {
            renderStage_ = "reference-frame";
            const auto refTime = referenceTime(arguments.time);
            if (refTime != arguments.time) {
                std::unique_ptr<OFX::Image> reference(sourceClip_->fetchImage(refTime));
                validateImage(reference.get());
                auto referencePixels =
                    packedFrame(*reference, refTime, bounds, isCuda, cudaStream).pixels;
                if (current.flow.method != resolve_dlss5::FlowMethod::None)
                    current.referencePixels = std::move(referencePixels);
                else
                    temporalReference = std::move(referencePixels);
            }
        }

        // Share Feature18Runtime's D3D12 device with AmdFlow to avoid a 2nd D3D12 device
        if (auto* sharedDev = runtime_->deviceForPostprocessing()) {
            flow_.setSharedDevice(sharedDev);
        }

        const bool afActive = !diagActive &&
                              temporal.mode != resolve_dlss5::AntiFlickerMode::Off &&
                              temporal.strength > 0.0f;

        resolve_dlss5::RuntimeTimings nrTimings;
        bool modelReset = false;
        const auto cacheHitsBefore = timeline_.stats().cacheHits;
        renderStage_ = "nr";

        // Run GPU-accelerated NR + Detail + Upsample + Composite directly inside Feature18Runtime!
        // When Anti-flicker is off, Feature18Runtime also applies Mix & OutputView on GPU in 1 pass.
        resolve_dlss5::NeuralPostOptions postOpts;
        postOpts.outputView = afActive ? 0 : view;
        postOpts.outputMix = afActive ? 1.0f : static_cast<float>(mix);
        postOpts.splitPosition = splitPos;
        postOpts.flipY = true;
        postOpts.writeGuide = false;

        // Pass full settings (with detail/diagnostic) to GPU runtime while timeline_ tracks NR history
        const bool canUseTimelineHistory = true;
        if (canUseTimelineHistory) {
            const auto evaluated = timeline_.render(
                arguments.time, current,
                [&](const resolve_dlss5::CpuFrame& frame, bool reset) {
                    modelReset = reset;
                    std::vector<float> result(frame.pixels.size());
                    sharedMotion_.reset();
                    if (frame.flow.external ||
                        (!frame.referencePixels.empty() &&
                         frame.flow.method != resolve_dlss5::FlowMethod::None))
                        sharedMotion_ = guidance_.get(
                            arguments.time, width, height, frame.settings, frame.flow, frame.pixels,
                            frame.referencePixels, frame.motion, [&] {
                                return frame.flow.external
                                           ? frame.motion
                                           : flow_.estimate(frame.pixels, frame.referencePixels,
                                                            width, height, frame.settings,
                                                            frame.flow);
                            });
                    const auto& conf = flow_.lastConfidence();
                    const float* confPtr =
                        (sharedMotion_ && !frame.flow.external &&
                         frame.flow.method == resolve_dlss5::FlowMethod::Nvidia &&
                         conf.size() == static_cast<std::size_t>(width) * height)
                            ? conf.data()
                            : nullptr;
                    if (!runtime_->process(frame.pixels.data(), frame.width * 16, result.data(),
                                           frame.width * 16, frame.width, frame.height, settings,
                                           reset, false,
                                           sharedMotion_ ? sharedMotion_->data() : nullptr,
                                           &nrTimings, &postOpts, confPtr))
                        throw std::runtime_error(runtime_->lastError());
                    return result;
                },
                [&] { runtime_->reset(); }, [&] { return abort(); },
                preview ? resolve_dlss5::TimelineDomain::Interactive
                        : resolve_dlss5::TimelineDomain::Export,
                current.flow.external || current.flow.method != resolve_dlss5::FlowMethod::None
                    ? 1.0
                    : (preview ? 1.0 : sequenceFrameStep_));

            const bool timelineHit = timeline_.stats().cacheHits != cacheHitsBefore;
            if (timelineHit && (settings.detail != lastDetailSettings_ ||
                                settings.hdrTransferStrength != lastHdrTransferStrength_ ||
                                view != lastOutputView_ || mix != lastOutputMix_ ||
                                splitPos != lastSplitPosition_)) {
                // Re-run GPU post-processing only (hits Feature18Runtime's GPU Pass-Suffix Cache, 0 NGX calls!)
                outPixels.resize(sourcePixels.size());
                if (!runtime_->process(sourcePixels.data(), width * 16, outPixels.data(),
                                       width * 16, width, height, settings, false, false,
                                       sharedMotion_ ? sharedMotion_->data() : nullptr, &nrTimings,
                                       &postOpts, nullptr))
                    throw std::runtime_error(runtime_->lastError());
            } else {
                outPixels = *evaluated;
            }
            lastDetailSettings_ = settings.detail;
            lastHdrTransferStrength_ = settings.hdrTransferStrength;
            lastOutputView_ = view;
            lastOutputMix_ = mix;
            lastSplitPosition_ = splitPos;
        }

        const auto temporalStart = Clock::now();
        renderStage_ = "antiflicker";
        if (afActive) {
            if (resolve_dlss5::needsTemporalMotion(temporal.mode) && !current.flow.external &&
                current.flow.method == resolve_dlss5::FlowMethod::None) {
                sharedMotion_.reset();
                if (!temporalReference.empty())
                    sharedMotion_ = guidance_.get(
                        arguments.time, width, height, current.settings, demand, current.pixels,
                        temporalReference, {}, [&] {
                            return flow_.estimate(current.pixels, temporalReference, width, height,
                                                  current.settings, demand);
                        });
            }
            resolve_dlss5::TemporalFrameContext context;
            context.time = arguments.time;
            context.fps = temporalFrameRate();
            context.frameStep = preview ? 1 : sequenceFrameStep_;
            context.width = width;
            context.height = height;
            context.originX = bounds.x1;
            context.originY = bounds.y1;
            context.scaleX = arguments.renderScale.x;
            context.scaleY = arguments.renderScale.y;
            context.pixelAspect = source->getPixelAspectRatio();
            context.interactive = preview;
            context.reset = modelReset;
            context.inputRevision = timeline_.stats().evaluatedFrames;
            context.guidanceRevision =
                resolve_dlss5::needsTemporalMotion(temporal.mode) ? guidance_.revision() : 0;
            context.source = timeline_.sourceDigest();
            context.hasReference =
                resolve_dlss5::needsTemporalMotion(temporal.mode) && !demand.external &&
                (!current.referencePixels.empty() || !temporalReference.empty());
            context.reference = guidance_.referenceDigest();
            context.guidance = resolve_dlss5::needsTemporalMotion(temporal.mode)
                                   ? demand
                                   : resolve_dlss5::FlowSettings{};
            if (context.fps > 0 && std::isfinite(context.pixelAspect) && context.pixelAspect > 0) {
                antiFlicker_.setGpuDevice(runtime_->deviceForPostprocessing());
                antiFlicker_.process(context, settings, temporal, sourcePixels, outPixels,
                                     sharedMotion_ ? std::span<const float>(*sharedMotion_)
                                                   : std::span<const float>{});
                temporalWarning_.clear();
            } else {
                antiFlicker_.setGpuDevice(nullptr);
                antiFlicker_.invalidate();
                temporalWarning(
                    "Anti-flicker needs a valid media frame rate/pixel aspect ratio. "
                    "Set Frame Rate Override in Motion & Anti-flicker when the host omits it.");
            }
            applyOutputViewCpu(sourcePixels.data(), width * 16, outPixels.data(), width * 16, width,
                               height, mix, view, splitPos);
        } else {
            // Diagnostic view or Anti-flicker off: bypass history cleanly
            if (!diagActive) {
                antiFlicker_.setGpuDevice(nullptr);
                antiFlicker_.invalidate();
                lastTemporalFps_ = 0;
                frameRateSource_ = "unused";
                temporalWarning_.clear();
            }
        }

        const auto end = Clock::now();
        ++renderCount_;
        if (renderCount_ <= 3 || end - lastTimingLog_ >= std::chrono::seconds(1)) {
            lastTimingLog_ = end;
            resolve_dlss5::writeDiagnosticLog(
                "Render timing ms: time=" + std::to_string(arguments.time) +
                ", size=" + std::to_string(width) + "x" + std::to_string(height) +
                ", scale=" + std::to_string(settings.inferenceScalePercent) + "%" +
                ", passes=" + std::to_string(settings.passCount) +
                ", total=" + std::to_string(milliseconds(start, end)) +
                ", fetch=" + std::to_string(milliseconds(start, fetched)) +
                ", nr-prep=" + std::to_string(nrTimings.prepareMs) +
                ", nr-gpu=" + std::to_string(nrTimings.submitWaitMs) +
                ", nr-readback=" + std::to_string(nrTimings.readbackMs) +
                ", pass-cache=" + (nrTimings.passCacheHit ? "hit" : "miss") +
                ", af=" + std::to_string(milliseconds(temporalStart, end)) +
                ", preview=" + std::to_string(preview));
        }
    }

    bool isIdentity(const OFX::IsIdentityArguments& arguments, OFX::Clip*& identityClip,
                    double& identityTime) override {
        int view = 0;
        outputView_->getValueAtTime(arguments.time, view);
        int diag = 0;
        diagnosticView_->getValueAtTime(arguments.time, diag);
        if (!enabled_->getValueAtTime(arguments.time) ||
            view == static_cast<int>(OutputView::Original) ||
            (diag == 0 && view == static_cast<int>(OutputView::Processed) &&
             (outputMix_->getValueAtTime(arguments.time) == 0.0 ||
              residualStrength_->getValueAtTime(arguments.time) == 0.0))) {
            identityClip = sourceClip_;
            identityTime = arguments.time;
            return true;
        }
        return false;
    }

    void getFramesNeeded(const OFX::FramesNeededArguments& arguments,
                         OFX::FramesNeededSetter& setter) override {
        const auto flow = demandedFlowAt(arguments.time);
        const auto ref = flow.external || flow.method == resolve_dlss5::FlowMethod::None
                             ? arguments.time
                             : referenceTime(arguments.time);
        setter.setFramesNeeded(*sourceClip_, {ref, arguments.time});
        if (flow.external && motionClip_->isConnected())
            setter.setFramesNeeded(*motionClip_, {arguments.time, arguments.time});
    }

    void changedParam(const OFX::InstanceChangedArgs& args, const std::string& name) override {
        if (name == kParamRuntimeStatus || name == kParamExternalWarning ||
            name == kParamLegacyMotionStatus)
            return;
        std::scoped_lock lock(stateMutex_);

        // Clear legacy hidden encoding once user explicitly chooses nrColorSpace
        if (name == kParamColorSpace) {
            try {
                int legacy = 0;
                legacyInputEncoding_->getValue(legacy);
                if (legacy != 0) legacyInputEncoding_->setValue(0);
            } catch (...) {
            }
        }

        if (name == kParamPassCount || name == kParamColorSpace ||
            name == kParamLegacyInputEncoding || name == kParamExternalMotion ||
            name == kParamFlowMethod || name == kParamAfMode || name == kParamAfFlow ||
            name == kParamAfStrength || name == kParamOutputView) {
            refreshParameterVisibility(true, args.time);
        }

        if (name == kParamApplyMagpie072Preset) {
            modelPreset_->setValue(2);
            autoMask_->setValue(true);
            uiCorrection_->setValue(true);
            skinStructure_->setValue(0.25);
            fetchDoubleParam(kParamLowFrequency)->setValue(1.25);
            fetchDoubleParam(kParamChromaProtection)->setValue(0.5);
            fetchDoubleParam(kParamDarkProtection)->setValue(0.75);
            fetchDoubleParam(kParamHighlightProtection)->setValue(1.0);
            fetchDoubleParam(kParamCompression)->setValue(0.1);
            fetchChoiceParam(kParamFlowMethod)->setValue(3);
            fetchChoiceParam(kParamLaminarQuality)->setValue(2);
            fetchChoiceParam(kParamAfMode)->setValue(2);
            refreshParameterVisibility(true, args.time);
            resetRequested_ = true;
            antiFlicker_.invalidate();
            lastGpuTemporalValid_ = false;
            updateRuntimeStatusLabel();
            return;
        }

        if (name == kParamReset) {
            resetRequested_ = true;
            antiFlicker_.invalidate();
            lastGpuTemporalValid_ = false;
            updateRuntimeStatusLabel();
            return;
        }

        // Ignore legacy secret params
        if (name == kParamLegacyAdvanced || name == kParamLegacyGuidanceFlag ||
            name == "nrHistoryStartMode" || name == "nrHistoryStartFrame" ||
            name == kParamLegacyGuidanceMode || name == kParamLegacyDepthConvention ||
            name == kParamLegacyMotionScaleX || name == kParamLegacyMotionScaleY) {
            return;
        }

        const auto flow = demandedFlowAt(args.time);
        const auto nrFlow = flowAt(args.time);
        if (name == kParamAfFlow &&
            (nrFlow.external || nrFlow.method != resolve_dlss5::FlowMethod::None ||
             !resolve_dlss5::needsTemporalMotion(antiFlickerAt(args.time).mode)))
            return;
        if ((flow.external && (name == kParamFlowMethod || name == kParamAmdQuality ||
                               name == kParamNvidiaQuality || name == kParamLaminarQuality)) ||
            (!flow.external && name.starts_with("nrExternal")) ||
            (!flow.external && name == kParamAmdQuality &&
             flow.method != resolve_dlss5::FlowMethod::Amd) ||
            (!flow.external && name == kParamNvidiaQuality &&
             flow.method != resolve_dlss5::FlowMethod::Nvidia) ||
            (!flow.external && name == kParamLaminarQuality && !isLaminarFlow(flow.method)))
            return;

        if (name.starts_with("nrAntiFlicker") || name == kParamAfFlow ||
            (nrFlow.method == resolve_dlss5::FlowMethod::None &&
             (name == kParamAmdQuality || name == kParamNvidiaQuality ||
              name == kParamLaminarQuality))) {
            antiFlicker_.invalidate();
            lastGpuTemporalValid_ = false;
            return;
        }

        const bool outputOnly =
            name == kParamOutputMix || name == kParamOutputView || name == kParamSplitPosition ||
            name == kParamDiagnosticView || name == kParamHdrTransfer ||
            name == kParamResidualStrength || name == kParamResidualLightness ||
            name == kParamResidualChroma || name == kParamMidtone || name == kParamDarkening ||
            name == kParamBrightening || name == kParamHueProtection ||
            name == kParamChromaProtection || name == kParamDarkProtection ||
            name == kParamHighlightProtection || name == kParamCompression ||
            name == kParamLowFrequency || name == kParamHighFrequency;
        if (!outputOnly) {
            int count = 0;
            fetchChoiceParam(kParamPassCount)->getValue(count);
            if ((count < 1 && name.starts_with("nrPass2")) ||
                (count < 2 && name.starts_with("nrPass3")))
                return;
            resetRequested_ = true;
        }
        if (name != kParamOutputMix && name != kParamOutputView && name != kParamSplitPosition) {
            antiFlicker_.invalidate();
            lastGpuTemporalValid_ = false;
        }
        if (name == kParamOutputMix && outputMix_->getValueAtTime(args.time) == 0.0) {
            antiFlicker_.invalidate();
            lastGpuTemporalValid_ = false;
        }
        updateRuntimeStatusLabel();
    }

    void changedClip(const OFX::InstanceChangedArgs&, const std::string&) override {
        std::scoped_lock lock(stateMutex_);
        resetRequested_ = true;
        refreshExternalMotionWarning();
    }

    void beginSequenceRender(const OFX::BeginSequenceRenderArguments& args) override {
        std::scoped_lock lock(stateMutex_);
        sequenceFrameStep_ =
            std::isfinite(args.frameStep) && args.frameStep > 0 ? args.frameStep : 1;
        sequenceInteractive_ = args.isInteractive || args.interactiveRenderStatus;
        if (!sequenceInteractive_ && args.frameRange.max > args.frameRange.min) {
            timeline_.invalidate();
            flow_.reset();
            guidance_.invalidate();
            sharedMotion_.reset();
            antiFlicker_.invalidate();
            lastCudaTimeValid_ = false;
            lastGpuTemporalValid_ = false;
        }
        resolve_dlss5::writeDiagnosticLog(
            "Sequence begin: frameStep=" + std::to_string(args.frameStep) + ", range=" +
            std::to_string(args.frameRange.min) + ":" + std::to_string(args.frameRange.max) +
            ", interactive=" + std::to_string(args.isInteractive));
    }

    void endSequenceRender(const OFX::EndSequenceRenderArguments&) override {
        resolve_dlss5::writeDiagnosticLog("Sequence end");
    }

    // Accessors for SplitOverlayInteract
    OFX::Clip* sourceClip() const noexcept { return sourceClip_; }
    OFX::ChoiceParam* outputViewParam() const noexcept { return outputView_; }
    OFX::DoubleParam* splitPositionParam() const noexcept { return splitPosition_; }

   private:
    void detectResolvePage() noexcept {
        try {
            const std::string page =
                getPropertySet().propGetString(kOfxImageEffectPropResolvePage, false);
            if (!page.empty()) {
                resolvePage_ = page;
            }
        } catch (...) {
            // Non-Resolve hosts (e.g. OfxHarness.py) omit this extension property.
            resolvePage_.clear();
        }
    }

    void updateRuntimeStatusLabel() noexcept {
        try {
            runtimeStatus_->setValue(runtime_->runtimeStatus(cudaBridge_->isActive()));
        } catch (...) {
        }
    }

    void resetAfterFailure() noexcept {
        try {
            timeline_.invalidate();
            antiFlicker_.setGpuDevice(nullptr);
            antiFlicker_.invalidate();
            guidance_.invalidate();
            sharedMotion_.reset();
            flow_.reset();
            cudaBridge_->reset();
            gpuTemporal_.reset();
            lastCudaTimeValid_ = false;
            lastGpuTemporalValid_ = false;
            resetRequested_ = true;
        } catch (...) {
            resetRequested_ = true;
        }
    }

    void notifyWithoutThrow(const std::string& text, bool error) noexcept {
        try {
            const auto* host = OFX::getImageEffectHostDescription();
            if (error && host && host->supportsMessageSuiteV2) {
                setPersistentMessage(OFX::Message::eMessageError, "ResolveDlss5Runtime", text);
                runtimeErrorVisible_ = true;
            } else {
                sendMessage(OFX::Message::eMessageLog, "ResolveDlss5Runtime", text);
            }
        } catch (...) {
        }
    }

    void clearRuntimeMessage() noexcept {
        if (runtimeErrorVisible_) {
            try {
                const auto* host = OFX::getImageEffectHostDescription();
                if (host && host->supportsMessageSuiteV2) clearPersistentMessage();
            } catch (...) {
            }
            runtimeErrorVisible_ = false;
        }
        runtimeError_.clear();
    }

    void reportRuntimeError(const OFX::RenderArguments& args, bool preview, int status,
                            const char* error) noexcept {
        try {
            const std::string cause = std::string(renderStage_) + ": " + error;
            const bool changed = cause != runtimeError_;
            const auto now = std::chrono::steady_clock::now();
            if (changed || now - lastErrorLog_ >= std::chrono::seconds(1)) {
                lastErrorLog_ = now;
                resolve_dlss5::writeDiagnosticLog(
                    "Render failed: " + cause + ", status=" + std::to_string(status) +
                    ", time=" + std::to_string(args.time) + ", preview=" + std::to_string(preview) +
                    ", CUDA=" + std::to_string(args.isEnabledCudaRender));
            }
            runtimeError_ = cause;
            if (changed) notifyWithoutThrow(cause, true);
        } catch (...) {
        }
    }

    bool copyPreviewSource(const OFX::RenderArguments& args) noexcept {
        if (args.isEnabledOpenCLRender || args.isEnabledMetalRender) return false;
        try {
            if (abort()) return false;
            std::unique_ptr<OFX::Image> source(sourceClip_->fetchImage(args.time));
            std::unique_ptr<OFX::Image> output(destinationClip_->fetchImage(args.time));
            validateImage(source.get());
            validateImage(output.get());
            const auto w = args.renderWindow;
            if (w.x2 < w.x1 || w.y2 < w.y1) return false;
            if (w.x1 == w.x2 || w.y1 == w.y2) return true;
            if (args.isEnabledCudaRender) {
                const auto sb = source->getBounds();
                const auto db = output->getBounds();
                if (source->getRowBytes() < 0 || output->getRowBytes() < 0) return false;
                CUDA_MEMCPY2D copy{};
                copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                copy.srcDevice = reinterpret_cast<CUdeviceptr>(source->getPixelData());
                copy.srcXInBytes = static_cast<std::size_t>(w.x1 - sb.x1) * 16ULL;
                copy.srcY = static_cast<std::size_t>(w.y1 - sb.y1);
                copy.srcPitch = static_cast<std::size_t>(source->getRowBytes());
                copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
                copy.dstDevice = reinterpret_cast<CUdeviceptr>(output->getPixelData());
                copy.dstXInBytes = static_cast<std::size_t>(w.x1 - db.x1) * 16ULL;
                copy.dstY = static_cast<std::size_t>(w.y1 - db.y1);
                copy.dstPitch = static_cast<std::size_t>(output->getRowBytes());
                copy.WidthInBytes = static_cast<std::size_t>(w.x2 - w.x1) * 16ULL;
                copy.Height = static_cast<std::size_t>(w.y2 - w.y1);
                const CUstream stream = static_cast<CUstream>(args.pCudaStream);
                return cuMemcpy2DAsync(&copy, stream) == CUDA_SUCCESS;
            }
            for (int y = w.y1; y < w.y2; ++y)
                std::memcpy(output->getPixelAddress(w.x1, y), source->getPixelAddress(w.x1, y),
                            static_cast<size_t>(w.x2 - w.x1) * 16);
            return true;
        } catch (...) {
            return false;
        }
    }

    void temporalWarning(const std::string& warning) {
        if (warning == temporalWarning_) return;
        temporalWarning_ = warning;
        resolve_dlss5::writeDiagnosticLog("Temporal warning: " + warning);
        notifyWithoutThrow(warning, false);
    }

    double temporalFrameRate() {
        const double manual = fetchDoubleParam(kParamAfFrameRate)->getValue();
        const auto valid = [](double fps) { return std::isfinite(fps) && fps > 0; };
        double fps = 0;
        const auto read = [&](const char* label, auto getter) {
            try {
                const double value = getter();
                if (valid(value)) {
                    frameRateSource_ = label;
                    return value;
                }
            } catch (...) {
            }
            return 0.0;
        };
        if (valid(manual)) {
            fps = manual;
            frameRateSource_ = "manual";
        } else {
            fps = read("source", [&] { return sourceClip_->getFrameRate(); });
            if (!fps)
                fps = read("unmapped-source", [&] { return sourceClip_->getUnmappedFrameRate(); });
            if (!fps) fps = read("effect", [&] { return getFrameRate(); });
        }
        lastTemporalFps_ = fps;
        if (!fps) frameRateSource_ = "unknown";
        return fps;
    }

    void refreshExternalMotionWarning(bool atTime = false, double time = 0.0) noexcept {
        try {
            auto* extParam = fetchBooleanParam(kParamExternalMotion);
            const bool external = atTime ? extParam->getValueAtTime(time) : extParam->getValue();
            const bool showWarning = isFusionContext() && external && !motionClip_->isConnected();
            auto* warnParam = fetchStringParam(kParamExternalWarning);
            warnParam->setIsSecret(!showWarning);
            if (showWarning) {
                warnParam->setValue("Connect MotionVectors input in Fusion");
            }
        } catch (...) {
        }
    }

    resolve_dlss5::AntiFlickerSettings antiFlickerAt(double time, bool atTime = true) const {
        resolve_dlss5::AntiFlickerSettings s;
        int mode = 0;
        auto* modeParam = fetchChoiceParam(kParamAfMode);
        if (atTime)
            modeParam->getValueAtTime(time, mode);
        else
            modeParam->getValue(mode);
        s.mode = static_cast<resolve_dlss5::AntiFlickerMode>(mode);
        auto* strParam = fetchDoubleParam(kParamAfStrength);
        s.strength =
            static_cast<float>(atTime ? strParam->getValueAtTime(time) : strParam->getValue());
        auto* respParam = fetchDoubleParam(kParamAfResponse);
        s.responseSeconds =
            static_cast<float>((atTime ? respParam->getValueAtTime(time) : respParam->getValue()) *
                               0.001);
        return s;
    }

    resolve_dlss5::FlowSettings flowAt(double time, bool atTime = true) const {
        resolve_dlss5::FlowSettings s;
        auto getChoice = [&](const char* id) {
            int v = 0;
            auto* p = fetchChoiceParam(id);
            if (atTime)
                p->getValueAtTime(time, v);
            else
                p->getValue(v);
            return v;
        };
        auto getBool = [&](const char* id) {
            auto* p = fetchBooleanParam(id);
            return atTime ? p->getValueAtTime(time) : p->getValue();
        };
        auto getDbl = [&](const char* id) {
            auto* p = fetchDoubleParam(id);
            return atTime ? p->getValueAtTime(time) : p->getValue();
        };
        s.method = static_cast<resolve_dlss5::FlowMethod>(getChoice(kParamFlowMethod));
        s.amdQuality = getChoice(kParamAmdQuality);
        s.nvidiaQuality = getChoice(kParamNvidiaQuality) + 1;
        s.laminarQuality = std::clamp(getChoice(kParamLaminarQuality), 0, 2);
        s.external = isFusionContext() && getBool(kParamExternalMotion);
        s.xChannel = getChoice(kParamExternalX);
        s.yChannel = getChoice(kParamExternalY);
        s.units = static_cast<resolve_dlss5::FlowUnits>(getChoice(kParamExternalUnits));
        s.yUp = getBool(kParamExternalYUp);
        s.scaleX = static_cast<float>(getDbl(kParamExternalScaleX));
        s.scaleY = static_cast<float>(getDbl(kParamExternalScaleY));
        return s;
    }

    resolve_dlss5::FlowSettings demandedFlowAt(double time, bool atTime = true) const {
        const auto s = antiFlickerAt(time, atTime);
        int fallback = 2;
        auto* p = fetchChoiceParam(kParamAfFlow);
        if (atTime)
            p->getValueAtTime(time, fallback);
        else
            p->getValue(fallback);
        resolve_dlss5::FlowMethod fbMethod = resolve_dlss5::FlowMethod::LaminarDis;
        switch (fallback) {
            case 0:
                fbMethod = resolve_dlss5::FlowMethod::Amd;
                break;
            case 1:
                fbMethod = resolve_dlss5::FlowMethod::Nvidia;
                break;
            case 3:
                fbMethod = resolve_dlss5::FlowMethod::LaminarCpmLk;
                break;
            case 2:
            default:
                fbMethod = resolve_dlss5::FlowMethod::LaminarDis;
                break;
        }
        return resolve_dlss5::guidanceDemand(
            flowAt(time, atTime), resolve_dlss5::needsTemporalMotion(s.mode) && s.strength > 0,
            fbMethod);
    }

    double referenceTime(double time) const {
        const auto range = sourceClip_->getFrameRange();
        if (std::isfinite(range.min) && std::isfinite(range.max) && range.min <= range.max &&
            time - 1 < range.min)
            return time;
        return time - 1;
    }

    resolve_dlss5::InputEncoding resolveInputEncoding(double time, bool atTime = true) const {
        int cs = 0;
        int legacy = 0;
        if (atTime) {
            colorSpace_->getValueAtTime(time, cs);
            legacyInputEncoding_->getValueAtTime(time, legacy);
        } else {
            colorSpace_->getValue(cs);
            legacyInputEncoding_->getValue(legacy);
        }
        // Option A legacy project migration: if legacy nrInputEncoding was non-zero
        // and new nrColorSpace is still untouched (0), honour legacy encoding cleanly.
        if (cs == 0 && legacy != 0) {
            return static_cast<resolve_dlss5::InputEncoding>(std::clamp(legacy, 0, 6));
        }
        return colorSpaceToEncoding(cs);
    }

    void refreshParameterVisibility(bool atTime = false, double time = 0.0) {
        const auto choice = [&](const char* id) {
            int value = 0;
            auto* param = fetchChoiceParam(id);
            if (atTime)
                param->getValueAtTime(time, value);
            else
                param->getValue(value);
            return value;
        };
        const auto show = [&](const std::string& id, bool visible) {
            getParam(id)->setIsSecret(!visible);
        };

        // Pass 2 / Pass 3 conditional visibility (Pass 1 always visible inside Neural Passes)
        const int count = std::clamp(choice(kParamPassCount), 0, 2) + 1;
        for (int pass = 2; pass <= 3; ++pass) {
            const std::string prefix = "nrPass" + std::to_string(pass);
            show(prefix + "Group", pass <= count);
            for (const char* suffix : {"Style", "Intensity", "Tone", "Structure", "Skin", "Mask",
                                       "UiCorrection"})
                show(prefix + suffix, pass <= count);
        }

        // HDR Reference group conditional on HDR color spaces
        const bool hdr = isHdrEncoding(resolveInputEncoding(time, atTime));
        show("nrHdrControls", hdr);
        for (const char* id :
             {kParamReferenceWhite, kParamPeakNits, kParamPaperWhite, kParamHdrTransfer})
            show(id, hdr);

        // Motion & Anti-flicker conditional visibility
        const bool fusion = isFusionContext();
        const auto flow = flowAt(time, atTime);
        const auto demand = demandedFlowAt(time, atTime);
        const auto temporal = antiFlickerAt(time, atTime);
        const bool temporalActive = temporal.mode != resolve_dlss5::AntiFlickerMode::Off;

        show(kParamFlowMethod, !flow.external);
        show(kParamAmdQuality, !flow.external && demand.method == resolve_dlss5::FlowMethod::Amd);
        show(kParamNvidiaQuality,
             !flow.external && demand.method == resolve_dlss5::FlowMethod::Nvidia);
        show(kParamLaminarQuality, !flow.external && isLaminarFlow(demand.method));

        show(kParamExternalMotion, fusion);
        for (const char* id : {kParamExternalX, kParamExternalY, kParamExternalUnits,
                               kParamExternalYUp, kParamExternalScaleX, kParamExternalScaleY})
            show(id, fusion && flow.external);
        refreshExternalMotionWarning(atTime, time);

        show(kParamAfFlow, !flow.external && flow.method == resolve_dlss5::FlowMethod::None &&
                               resolve_dlss5::needsTemporalMotion(temporal.mode));
        show(kParamAfStrength, temporalActive);
        show(kParamAfResponse, temporalActive);
        show(kParamAfFrameRate, temporalActive);

        // Split Position visible only when Output View == Split View (2)
        const int view = choice(kParamOutputView);
        show(kParamSplitPosition, view == static_cast<int>(OutputView::SplitView));
    }

    static void validateImage(const OFX::Image* image) {
        if (!image || image->getPixelDepth() != OFX::eBitDepthFloat ||
            image->getPixelComponents() != OFX::ePixelComponentRGBA)
            OFX::throwSuiteStatusException(kOfxStatErrImageFormat);
    }

    static bool isCudaDevicePtr(const void* ptr) noexcept {
        if (!ptr) return false;
        unsigned int memType = 0;
        const CUresult r = cuPointerGetAttribute(&memType, CU_POINTER_ATTRIBUTE_MEMORY_TYPE,
                                                 reinterpret_cast<CUdeviceptr>(ptr));
        return r == CUDA_SUCCESS && memType == CU_MEMORYTYPE_DEVICE;
    }

    static void copyOfxImageToHost(const OFX::Image& image, OfxRectI expected, bool isCuda,
                                   CUstream stream, std::vector<float>& pixels) {
        const auto b = image.getBounds();
        if (b.x1 != expected.x1 || b.x2 != expected.x2 || b.y1 != expected.y1 ||
            b.y2 != expected.y2)
            throw std::runtime_error(
                "History image bounds changed; incompatible source/proxy geometry");
        const int w = b.x2 - b.x1;
        const int h = b.y2 - b.y1;
        const int rowBytes = image.getRowBytes();
        if (w <= 0 || h <= 0 ||
            std::abs(static_cast<int64_t>(rowBytes)) < static_cast<int64_t>(w) * 16)
            throw std::runtime_error("Invalid source image stride");
        pixels.resize(static_cast<size_t>(w) * h * 4);
        const bool cudaMem = isCuda || isCudaDevicePtr(image.getPixelData());
        if (cudaMem) {
            if (rowBytes >= 0) {
                CUDA_MEMCPY2D copy{};
                copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
                copy.srcDevice = reinterpret_cast<CUdeviceptr>(image.getPixelData());
                copy.srcPitch = static_cast<std::size_t>(rowBytes);
                copy.dstMemoryType = CU_MEMORYTYPE_HOST;
                copy.dstHost = pixels.data();
                copy.dstPitch = static_cast<std::size_t>(w) * 16ULL;
                copy.WidthInBytes = static_cast<std::size_t>(w) * 16ULL;
                copy.Height = static_cast<std::size_t>(h);
                if (cuMemcpy2DAsync(&copy, stream) != CUDA_SUCCESS ||
                    cuStreamSynchronize(stream) != CUDA_SUCCESS) {
                    throw std::runtime_error("CUDA image DtoH staging copy failed");
                }
            } else {
                const std::size_t bytesPerRow = static_cast<std::size_t>(w) * 16ULL;
                for (int y = 0; y < h; ++y) {
                    const auto srcRow =
                        reinterpret_cast<CUdeviceptr>(image.getPixelAddress(b.x1, b.y1 + y));
                    if (!srcRow ||
                        cuMemcpyDtoHAsync(pixels.data() + static_cast<size_t>(y) * w * 4, srcRow,
                                          bytesPerRow, stream) != CUDA_SUCCESS) {
                        throw std::runtime_error("CUDA negative-stride image DtoH copy failed");
                    }
                }
                if (cuStreamSynchronize(stream) != CUDA_SUCCESS) {
                    throw std::runtime_error("CUDA stream synchronize failed during DtoH");
                }
            }
            return;
        }
        for (int y = 0; y < h; ++y) {
            const auto* row = static_cast<const float*>(image.getPixelAddress(b.x1, b.y1 + y));
            if (!row) throw std::runtime_error("Source image row unavailable");
            std::memcpy(pixels.data() + static_cast<size_t>(y) * w * 4, row,
                        static_cast<size_t>(w) * 16);
        }
    }

    resolve_dlss5::CpuFrame packedFrame(const OFX::Image& image, double time, OfxRectI expected,
                                        bool isCuda = false, CUstream stream = nullptr) const {
        const auto b = image.getBounds();
        resolve_dlss5::CpuFrame frame;
        frame.width = b.x2 - b.x1;
        frame.height = b.y2 - b.y1;
        copyOfxImageToHost(image, expected, isCuda, stream, frame.pixels);
        frame.settings = settingsAt(time);
        frame.settings.premultiplied =
            image.getPreMultiplication() == OFX::eImagePreMultiplied ||
            premultiplied_->getValueAtTime(time);
        frame.settings.detail = {};
        frame.settings.hdrTransferStrength = 1;
        return frame;
    }

    static void applyOutputViewCpu(const float* source, int sourceRowBytes, float* destination,
                                   int destinationRowBytes, int width, int height, double mixValue,
                                   int viewValue, float splitPos) {
        const float mix = static_cast<float>(std::clamp(mixValue, 0.0, 1.0));
        const auto view = static_cast<OutputView>(viewValue);
        if (view == OutputView::Processed && mix >= 1.0f) return;
        const int splitX =
            std::clamp(static_cast<int>(std::lround(splitPos * width)), 0, width);
        resolve_dlss5::parallelRows(height, static_cast<std::size_t>(width) * height,
                                    [&](int y) noexcept {
                                        const auto* srcRow = reinterpret_cast<const float*>(
                                            reinterpret_cast<const std::byte*>(source) +
                                            static_cast<std::ptrdiff_t>(y) * sourceRowBytes);
                                        auto* dstRow = reinterpret_cast<float*>(
                                            reinterpret_cast<std::byte*>(destination) +
                                            static_cast<std::ptrdiff_t>(y) * destinationRowBytes);
                                        for (int x = 0; x < width; ++x) {
                                            for (int c = 0; c < 3; ++c) {
                                                const int o = x * 4 + c;
                                                const float orig = srcRow[o];
                                                const float proc = dstRow[o];
                                                const float blended =
                                                    mix == 0.0f ? orig : orig + (proc - orig) * mix;
                                                if (view == OutputView::DifferenceX10) {
                                                    dstRow[o] = std::abs(blended - orig) * 10.0f;
                                                } else if (view == OutputView::SplitView) {
                                                    dstRow[o] = x < splitX ? orig : blended;
                                                } else if (view == OutputView::Original) {
                                                    dstRow[o] = orig;
                                                } else {
                                                    dstRow[o] = blended;
                                                }
                                            }
                                            dstRow[x * 4 + 3] = srcRow[x * 4 + 3];
                                        }
                                    });
    }

    resolve_dlss5::Feature18Settings settingsAt(double time) const {
        resolve_dlss5::Feature18Settings settings;
        settings.enabled = enabled_->getValueAtTime(time);
        int mp = 0;
        modelPreset_->getValueAtTime(time, mp);
        settings.modelPreset = static_cast<resolve_dlss5::ModelPreset>(std::clamp(mp, 0, 2));
        settings.inferenceScalePercent =
            std::clamp(fetchIntParam(kParamInferenceScale)->getValueAtTime(time), 25, 100);
        settings.inputEncoding = resolveInputEncoding(time, true);

        settings.uiCorrection = uiCorrection_->getValueAtTime(time);
        settings.intensity = static_cast<float>(intensity_->getValueAtTime(time));
        settings.localToneStrength = static_cast<float>(localTone_->getValueAtTime(time));
        settings.localStructureStrength = static_cast<float>(localStructure_->getValueAtTime(time));
        settings.skinStructureStrength = static_cast<float>(skinStructure_->getValueAtTime(time));
        settings.useAutoMask = autoMask_->getValueAtTime(time);
        settings.paperWhiteScale = static_cast<float>(paperWhite_->getValueAtTime(time));
        settings.hdrTransferStrength = static_cast<float>(hdrTransfer_->getValueAtTime(time));
        settings.referenceWhiteNits =
            static_cast<float>(fetchDoubleParam(kParamReferenceWhite)->getValueAtTime(time));
        settings.peakNits =
            static_cast<float>(fetchDoubleParam(kParamPeakNits)->getValueAtTime(time));

        int style = 0;
        style_->getValueAtTime(time, style);
        settings.style = style;

        int count = 0;
        fetchChoiceParam(kParamPassCount)->getValueAtTime(time, count);
        settings.passCount = std::clamp(count, 0, 2) + 1;
        for (int i = 0; i < settings.passCount - 1; ++i) {
            const std::string prefix = "nrPass" + std::to_string(i + 2);
            auto& p = settings.additionalPasses[static_cast<std::size_t>(i)];
            fetchChoiceParam(prefix + "Style")->getValueAtTime(time, p.style);
            p.uiCorrection = fetchBooleanParam(prefix + "UiCorrection")->getValueAtTime(time);
            p.intensity =
                static_cast<float>(fetchDoubleParam(prefix + "Intensity")->getValueAtTime(time));
            p.localToneStrength =
                static_cast<float>(fetchDoubleParam(prefix + "Tone")->getValueAtTime(time));
            p.localStructureStrength =
                static_cast<float>(fetchDoubleParam(prefix + "Structure")->getValueAtTime(time));
            p.skinStructureStrength =
                static_cast<float>(fetchDoubleParam(prefix + "Skin")->getValueAtTime(time));
            p.useAutoMask = fetchBooleanParam(prefix + "Mask")->getValueAtTime(time);
        }

        auto& d = settings.detail;
        d.strength = static_cast<float>(residualStrength_->getValueAtTime(time));
        d.lightness =
            static_cast<float>(fetchDoubleParam(kParamResidualLightness)->getValueAtTime(time));
        d.chroma = static_cast<float>(fetchDoubleParam(kParamResidualChroma)->getValueAtTime(time));
        d.midtone = static_cast<float>(fetchDoubleParam(kParamMidtone)->getValueAtTime(time));
        d.darkening = static_cast<float>(fetchDoubleParam(kParamDarkening)->getValueAtTime(time));
        d.brightening =
            static_cast<float>(fetchDoubleParam(kParamBrightening)->getValueAtTime(time));
        d.hueProtection =
            static_cast<float>(fetchDoubleParam(kParamHueProtection)->getValueAtTime(time));
        d.chromaProtection =
            static_cast<float>(fetchDoubleParam(kParamChromaProtection)->getValueAtTime(time));
        d.darkProtection =
            static_cast<float>(fetchDoubleParam(kParamDarkProtection)->getValueAtTime(time));
        d.highlightProtection =
            static_cast<float>(fetchDoubleParam(kParamHighlightProtection)->getValueAtTime(time));
        d.compression =
            static_cast<float>(fetchDoubleParam(kParamCompression)->getValueAtTime(time));
        d.lowFrequency =
            static_cast<float>(fetchDoubleParam(kParamLowFrequency)->getValueAtTime(time));
        d.highFrequency =
            static_cast<float>(fetchDoubleParam(kParamHighFrequency)->getValueAtTime(time));
        int diag = 0;
        diagnosticView_->getValueAtTime(time, diag);
        d.diagnosticView = static_cast<resolve_dlss5::DiagnosticView>(std::clamp(diag, 0, 7));
        return settings;
    }

    OFX::ContextEnum context_ = OFX::eContextFilter;
    std::string resolvePage_;

    OFX::Clip* destinationClip_ = nullptr;
    OFX::Clip* sourceClip_ = nullptr;
    OFX::Clip* motionClip_ = nullptr;

    OFX::ChoiceParam* colorSpace_ = nullptr;
    OFX::ChoiceParam* modelPreset_ = nullptr;
    OFX::DoubleParam* residualStrength_ = nullptr;
    OFX::DoubleParam* outputMix_ = nullptr;
    OFX::BooleanParam* enabled_ = nullptr;
    OFX::BooleanParam* uiCorrection_ = nullptr;
    OFX::ChoiceParam* style_ = nullptr;
    OFX::DoubleParam* intensity_ = nullptr;
    OFX::DoubleParam* localTone_ = nullptr;
    OFX::DoubleParam* localStructure_ = nullptr;
    OFX::DoubleParam* skinStructure_ = nullptr;
    OFX::BooleanParam* autoMask_ = nullptr;
    OFX::DoubleParam* paperWhite_ = nullptr;
    OFX::DoubleParam* hdrTransfer_ = nullptr;
    OFX::ChoiceParam* outputView_ = nullptr;
    OFX::DoubleParam* splitPosition_ = nullptr;
    OFX::ChoiceParam* diagnosticView_ = nullptr;
    OFX::BooleanParam* premultiplied_ = nullptr;
    OFX::StringParam* runtimeStatus_ = nullptr;
    OFX::PushButtonParam* reset_ = nullptr;
    OFX::ChoiceParam* legacyInputEncoding_ = nullptr;

    std::unique_ptr<resolve_dlss5::Feature18Runtime> runtime_;
    std::unique_ptr<resolve_dlss5::CudaD3D12Bridge> cudaBridge_;
    std::mutex stateMutex_;
    resolve_dlss5::TimelineProcessor timeline_;
    resolve_dlss5::OpticalFlow flow_;
    resolve_dlss5::FrameGuidanceCache guidance_;
    resolve_dlss5::FrameGuidanceCache::Output sharedMotion_;
    resolve_dlss5::AntiFlicker antiFlicker_;

    resolve_dlss5::DetailSettings lastDetailSettings_{};
    float lastHdrTransferStrength_ = 1.0f;
    int lastOutputView_ = 0;
    double lastOutputMix_ = 1.0;
    float lastSplitPosition_ = 0.5f;
    struct GpuTemporalEncodingKey {
        resolve_dlss5::InputEncoding encoding = resolve_dlss5::InputEncoding::Automatic;
        float paperWhiteScale = 1.0f;
        float referenceWhiteNits = 203.0f;
        float peakNits = 1000.0f;
        bool premultiplied = false;
        float hdrTransferStrength = 1.0f;
        bool operator==(const GpuTemporalEncodingKey&) const = default;
    };

    double lastCudaTime_ = 0.0;
    bool lastCudaTimeValid_ = false;
    std::shared_ptr<resolve_dlss5::TemporalGpu> gpuTemporal_;
    double lastGpuTemporalTime_ = 0.0;
    std::string lastGpuTemporalUniqueId_;
    int lastGpuTemporalWidth_ = 0;
    int lastGpuTemporalHeight_ = 0;
    resolve_dlss5::AntiFlickerSettings lastGpuTemporalSettings_{};
    resolve_dlss5::DetailSettings lastGpuTemporalDetail_{};
    GpuTemporalEncodingKey lastGpuTemporalEncoding_{};
    resolve_dlss5::FlowMethod lastGpuTemporalFlowMethod_ = resolve_dlss5::FlowMethod::None;
    int lastGpuTemporalFlowQuality_ = 0;
    bool lastGpuTemporalValid_ = false;
    std::vector<float> stagingSrc_;
    std::vector<float> stagingDst_;

    double sequenceFrameStep_ = 1;
    bool runtimeErrorVisible_ = false;
    bool sequenceInteractive_ = false;
    const char* renderStage_ = "idle";
    OfxRectI renderBounds_{}, renderOutputBounds_{};
    double lastTemporalFps_ = 0;
    std::string frameRateSource_ = "unused", runtimeError_, temporalWarning_;
    std::chrono::steady_clock::time_point lastErrorLog_{};
    bool resetRequested_ = true;
    std::uint64_t renderCount_ = 0;
    std::chrono::steady_clock::time_point lastTimingLog_{};
};

// ============================================================================
// Phase 3: Interactive Split View Viewer Overlay (OFX::OverlayInteract + OfxDrawSuiteV1)
// ============================================================================
class SplitOverlayInteract final : public OFX::OverlayInteract {
   public:
    SplitOverlayInteract(OfxInteractHandle handle, OFX::ImageEffect* effect)
        : OFX::OverlayInteract(handle), plugin_(dynamic_cast<ResolveDlss5Plugin*>(effect)) {
        if (plugin_) {
            try {
                addParamToSlaveTo(plugin_->outputViewParam());
                addParamToSlaveTo(plugin_->splitPositionParam());
            } catch (...) {
            }
        }
    }

    bool isSplitViewActive(double time) const noexcept {
        if (!plugin_ || !plugin_->outputViewParam() || !plugin_->splitPositionParam()) return false;
        try {
            int view = 0;
            plugin_->outputViewParam()->getValueAtTime(time, view);
            return view == static_cast<int>(OutputView::SplitView);
        } catch (...) {
            return false;
        }
    }

    bool draw(const OFX::DrawArgs& args) override {
        OfxDrawContextHandle ctx = OFX::Private::gDrawSuite ? args.context : nullptr;
        if (!ctx || !isSplitViewActive(args.time)) return false;

        const OfxRectD rod = plugin_->sourceClip()->getRegionOfDefinition(args.time);
        const double width = rod.x2 - rod.x1;
        const double height = rod.y2 - rod.y1;
        if (width <= 0.0 || height <= 0.0) return false;

        const double pos =
            std::clamp(plugin_->splitPositionParam()->getValueAtTime(args.time), 0.0, 1.0);
        const double splitX = rod.x1 + pos * width;
        const double midY = rod.y1 + 0.5 * height;
        const double px = std::max(args.pixelScale.x, 1.0);
        const double py = std::max(args.pixelScale.y, 1.0);

        // Dark shadow backdrop line for contrast on bright scenes
        const OfxRGBAColourF shadow{0.0f, 0.0f, 0.0f, 0.65f};
        OFX::Private::gDrawSuite->setColour(ctx, &shadow);
        OFX::Private::gDrawSuite->setLineWidth(ctx, 4.0f);
        const OfxPointD linePts[2]{{splitX, rod.y1}, {splitX, rod.y2}};
        OFX::Private::gDrawSuite->draw(ctx, kOfxDrawPrimitiveLines, linePts, 2);

        // Main wipe line (cyan highlight when dragging, crisp white otherwise)
        const OfxRGBAColourF mainCol =
            dragging_ ? OfxRGBAColourF{0.25f, 0.88f, 1.0f, 0.95f}
                      : OfxRGBAColourF{1.0f, 1.0f, 1.0f, 0.90f};
        OFX::Private::gDrawSuite->setColour(ctx, &mainCol);
        OFX::Private::gDrawSuite->setLineWidth(ctx, 1.5f);
        OFX::Private::gDrawSuite->draw(ctx, kOfxDrawPrimitiveLines, linePts, 2);

        // Center grip circle
        const double rX = 10.0 * px;
        const double rY = 10.0 * py;
        const OfxPointD gripPts[2]{{splitX - rX, midY - rY}, {splitX + rX, midY + rY}};
        OFX::Private::gDrawSuite->setLineWidth(ctx, 2.0f);
        OFX::Private::gDrawSuite->draw(ctx, kOfxDrawPrimitiveEllipse, gripPts, 2);

        // Subtle labels on left/right of the wipe bar
        const double labelY = rod.y2 - 24.0 * py;
        if (pos > 0.08) {
            const OfxPointD leftPt{splitX - 12.0 * px, labelY};
            OFX::Private::gDrawSuite->drawText(ctx, "Original", &leftPt,
                                               kOfxDrawTextAlignmentRight);
        }
        if (pos < 0.92) {
            const OfxPointD rightPt{splitX + 12.0 * px, labelY};
            OFX::Private::gDrawSuite->drawText(ctx, "DLSS NR", &rightPt,
                                               kOfxDrawTextAlignmentLeft);
        }
        return true;
    }

    bool penDown(const OFX::PenArgs& args) override {
        if (!isSplitViewActive(args.time)) return false;
        const OfxRectD rod = plugin_->sourceClip()->getRegionOfDefinition(args.time);
        const double width = rod.x2 - rod.x1;
        if (width <= 0.0) return false;
        const double pos =
            std::clamp(plugin_->splitPositionParam()->getValueAtTime(args.time), 0.0, 1.0);
        const double splitX = rod.x1 + pos * width;
        const double hitRadius = 14.0 * std::max(args.pixelScale.x, 1.0);
        if (std::abs(args.penPosition.x - splitX) <= hitRadius) {
            dragging_ = true;
            requestRedraw();
            return true;
        }
        return false;
    }

    bool penMotion(const OFX::PenArgs& args) override {
        if (!dragging_ || !isSplitViewActive(args.time)) return false;
        const OfxRectD rod = plugin_->sourceClip()->getRegionOfDefinition(args.time);
        const double width = rod.x2 - rod.x1;
        if (width <= 0.0) return false;
        const double newPos = std::clamp((args.penPosition.x - rod.x1) / width, 0.0, 1.0);
        plugin_->splitPositionParam()->setValue(newPos);
        requestRedraw();
        return true;
    }

    bool penUp(const OFX::PenArgs&) override {
        if (!dragging_) return false;
        dragging_ = false;
        requestRedraw();
        return true;
    }

   private:
    ResolveDlss5Plugin* plugin_ = nullptr;
    bool dragging_ = false;
};

class SplitOverlayInteractDescriptor final
    : public OFX::DefaultEffectOverlayDescriptor<SplitOverlayInteractDescriptor,
                                                 SplitOverlayInteract> {};

// ============================================================================
// Parameter Definition Helpers
// ============================================================================
OFX::BooleanParamDescriptor* defineBoolean(OFX::ImageEffectDescriptor& descriptor, const char* name,
                                           const char* label, const char* hint, bool defaultValue,
                                           OFX::GroupParamDescriptor* parent = nullptr) {
    auto* p = descriptor.defineBooleanParam(name);
    p->setLabels(label, label, label);
    p->setScriptName(name);
    p->setHint(hint);
    p->setDefault(defaultValue);
    if (parent) p->setParent(*parent);
    return p;
}

OFX::DoubleParamDescriptor* defineDouble(OFX::ImageEffectDescriptor& descriptor, const char* name,
                                         const char* label, const char* hint, double defaultValue,
                                         double minVal, double maxVal, double dispMin,
                                         double dispMax, double increment, int digits,
                                         OFX::GroupParamDescriptor* parent = nullptr) {
    auto* p = descriptor.defineDoubleParam(name);
    p->setLabels(label, label, label);
    p->setScriptName(name);
    p->setHint(hint);
    p->setDefault(defaultValue);
    p->setRange(minVal, maxVal);
    p->setDisplayRange(dispMin, dispMax);
    p->setIncrement(increment);
    p->setDigits(digits);
    p->setDoubleType(OFX::eDoubleTypePlain);
    if (parent) p->setParent(*parent);
    return p;
}

OFX::IntParamDescriptor* defineInt(OFX::ImageEffectDescriptor& descriptor, const char* name,
                                   const char* label, const char* hint, int defaultValue,
                                   int minVal, int maxVal, int dispMin, int dispMax,
                                   OFX::GroupParamDescriptor* parent = nullptr) {
    auto* p = descriptor.defineIntParam(name);
    p->setLabels(label, label, label);
    p->setScriptName(name);
    p->setHint(hint);
    p->setDefault(defaultValue);
    p->setRange(minVal, maxVal);
    p->setDisplayRange(dispMin, dispMax);
    if (parent) p->setParent(*parent);
    return p;
}

OFX::ChoiceParamDescriptor* defineChoice(OFX::ImageEffectDescriptor& descriptor, const char* name,
                                         const char* label, const char* hint, int defaultValue,
                                         std::initializer_list<const char*> options,
                                         OFX::GroupParamDescriptor* parent = nullptr) {
    auto* p = descriptor.defineChoiceParam(name);
    p->setLabels(label, label, label);
    p->setScriptName(name);
    p->setHint(hint);
    p->setDefault(defaultValue);
    for (const char* opt : options) p->appendOption(opt);
    if (parent) p->setParent(*parent);
    return p;
}

}  // namespace

ResolveDlss5PluginFactory::ResolveDlss5PluginFactory()
    : OFX::PluginFactoryHelper<ResolveDlss5PluginFactory>(kPluginIdentifier, kPluginVersionMajor,
                                                          kPluginVersionMinor) {}

OfxPluginEntryPoint* ResolveDlss5PluginFactory::getMainEntry() { return diagnosticMainEntry; }

OfxStatus ResolveDlss5PluginFactory::diagnosticMainEntry(const char* action, const void* handle,
                                                         OfxPropertySetHandle in,
                                                         OfxPropertySetHandle out) {
    if (action && in && std::strcmp(action, kOfxImageEffectActionRender) == 0) {
        static std::atomic<std::uint64_t> calls = 0;
        const auto call = ++calls;
        if (call <= 3 || call % 120 == 0) {
            const OFX::PropertySet args(in);
            resolve_dlss5::writeDiagnosticLog(
                "Raw render request: time=" +
                std::to_string(args.propGetDouble(kOfxPropTime, false)) +
                ", CUDA=" + std::to_string(args.propGetInt(kOfxImageEffectPropCudaEnabled, false)) +
                ", interactive=" +
                std::to_string(args.propGetInt(kOfxImageEffectPropInteractiveRenderStatus, false)));
        }
    }
    const auto status =
        OFX::FactoryMainEntryHelper<ResolveDlss5PluginFactory>::mainEntry(action, handle, in, out);
    if (status > kOfxStatOK && status < kOfxStatReplyYes)
        resolve_dlss5::writeDiagnosticLog(std::string("OFX action failed: ") +
                                          (action ? action : "<null>") +
                                          " status=" + std::to_string(status));
    return status;
}

void ResolveDlss5PluginFactory::load() {
    resolve_dlss5::writeDiagnosticLog("OFX plugin load action received (v" RESOLVE_DLSS5_VERSION ")");
}

void ResolveDlss5PluginFactory::unload() {
    resolve_dlss5::writeDiagnosticLog("OFX plugin unload action received");
}

void ResolveDlss5PluginFactory::describe(OFX::ImageEffectDescriptor& descriptor) try {
    resolve_dlss5::writeDiagnosticLog("OFX describe started");
    descriptor.setLabels(kPluginName, kPluginName, kPluginName);
    descriptor.setPluginGrouping(kPluginGrouping);
    descriptor.setPluginDescription(kPluginDescription);
    descriptor.addSupportedContext(OFX::eContextFilter);
    descriptor.addSupportedContext(OFX::eContextGeneral);
    descriptor.addSupportedBitDepth(OFX::eBitDepthFloat);
    descriptor.setSingleInstance(false);
    descriptor.setHostFrameThreading(false);
    descriptor.setRenderThreadSafety(OFX::eRenderInstanceSafe);
    try {
        descriptor.getPropertySet().propSetInt(kOfxImageEffectInstancePropSequentialRender, 2);
    } catch (const OFX::Exception::PropertyUnknownToHost&) {
    } catch (const OFX::Exception::PropertyValueIllegalToHost&) {
    }
    descriptor.setSupportsMultiResolution(kSupportsMultiResolution);
    descriptor.setSupportsTiles(kSupportsTiles);
    descriptor.setTemporalClipAccess(true);
    descriptor.setRenderTwiceAlways(false);
    descriptor.setSupportsMultipleClipPARs(kSupportsMultipleClipPars);
    descriptor.setSupportsOpenCLRender(false);
    // Phase 3: Advertise CUDA + CUDA Stream support backed by CudaD3D12Bridge
    // (with automatic safe CPU fallback for CPU hosts / OfxHarness).
    descriptor.setSupportsCudaRender(true);
    descriptor.setSupportsCudaStream(true);
    descriptor.setNoSpatialAwareness(false);
    // Phase 3: Interactive Split View wipe bar in Resolve Viewer
    descriptor.setOverlayInteractDescriptor(new SplitOverlayInteractDescriptor());
    resolve_dlss5::writeDiagnosticLog("OFX describe completed");
} catch (const std::exception& error) {
    resolve_dlss5::writeDiagnosticLog(std::string("OFX describe exception: ") + error.what());
    throw;
}

void ResolveDlss5PluginFactory::describeInContext(OFX::ImageEffectDescriptor& descriptor,
                                                  OFX::ContextEnum) try {
    resolve_dlss5::writeDiagnosticLog("OFX parameter context description started");
    auto* source = descriptor.defineClip(kOfxImageEffectSimpleSourceClipName);
    source->addSupportedComponent(OFX::ePixelComponentRGBA);
    source->setTemporalClipAccess(true);
    source->setSupportsTiles(kSupportsTiles);
    source->setIsMask(false);

    auto* destination = descriptor.defineClip(kOfxImageEffectOutputClipName);
    destination->addSupportedComponent(OFX::ePixelComponentRGBA);
    destination->setSupportsTiles(kSupportsTiles);

    auto* motion = descriptor.defineClip(kMotionClip);
    motion->addSupportedComponent(OFX::ePixelComponentRGBA);
    motion->setOptional(true);
    motion->setIsMask(false);
    motion->setSupportsTiles(kSupportsTiles);
    motion->setTemporalClipAccess(false);

    auto* page = descriptor.definePageParam("Controls");

    // ========================================================================
    // Top Quick Bar (4 essential controls, no folding)
    // ========================================================================
    page->addChild(*defineChoice(
        descriptor, kParamColorSpace, "Input Encoding",
        "Color space of the clip entering this node. HDR spaces reveal HDR Reference controls.", 0,
        {"sRGB", "Rec.709 (Gamma 2.4)", "Rec.2020 PQ", "Rec.2020 HLG", "Linear Rec.709",
         "Linear Rec.2020"}));
    page->addChild(*defineChoice(
        descriptor, kParamModelPreset, "Model Preset",
        "Global DLSSNR model preset (Magpie 0.6.14). Automatic uses the DLL default; "
        "CC Small FP8 is faster with lower VRAM usage.",
        0, {"Automatic (DLL Default)", "HT (Standard)", "CC Small FP8 (Fast)"}));
    page->addChild(*defineDouble(
        descriptor, kParamResidualStrength, "Overall Strength",
        "Scales the total neural correction before Oklab tone and protection controls.", 1.0, 0.0,
        2.0, 0.0, 2.0, 0.05, 2));
    page->addChild(*defineDouble(
        descriptor, kParamOutputMix, "Output Mix",
        "Linear blend between the original source frame (0) and the processed result (1).", 1.0,
        0.0, 1.0, 0.0, 1.0, 0.05, 2));

    // ========================================================================
    // Group 1: Color & Tone (Open by default)
    // ========================================================================
    auto* colorTone = descriptor.defineGroupParam("nrColorTone");
    colorTone->setLabels("Color & Tone", "Color & Tone", "Color & Tone");
    colorTone->setHint("Oklab perceptual tone and chroma controls applied once to the total residual.");
    colorTone->setOpen(true);
    page->addChild(*colorTone);

    auto* presetBtn = descriptor.definePushButtonParam(kParamApplyMagpie072Preset);
    presetBtn->setLabels("Apply Magpie 0.7.2 Preset", "Apply Magpie 0.7.2 Preset",
                         "Apply Magpie 0.7.2 Preset");
    presetBtn->setHint(
        "Applies Magpie 0.7.2 recommended settings (CC Small FP8, Auto Mask, UI Correction, "
        "Skin 0.25, Low Freq 1.25, Chroma/Dark/Highlight Protection 0.5/0.75/1.0, Compression 0.1, "
        "Laminar DIS++ Quality, Flow Anti-flicker).");
    presetBtn->setParent(*colorTone);
    page->addChild(*presetBtn);

    page->addChild(*defineDouble(descriptor, kParamResidualChroma, "Chroma Strength",
                                 "Scales Oklab chroma (a/b) changes introduced by DLSSNR.", 1.0,
                                 0.0, 2.0, 0.0, 2.0, 0.05, 2, colorTone));
    page->addChild(*defineDouble(descriptor, kParamResidualLightness, "Lightness",
                                 "Scales overall Oklab lightness (L) changes.", 1.0, 0.0, 2.0, 0.0,
                                 2.0, 0.05, 2, colorTone));
    page->addChild(*defineDouble(descriptor, kParamMidtone, "Midtone",
                                 "Scales lightness changes specifically in the midtone zone (L 0.35-0.72).",
                                 1.0, 0.0, 2.0, 0.0, 2.0, 0.05, 2, colorTone));
    page->addChild(*defineDouble(descriptor, kParamDarkening, "Shadow / Darkening",
                                 "Scales negative lightness deltas (local darkening & shadow structure).",
                                 1.0, 0.0, 2.0, 0.0, 2.0, 0.05, 2, colorTone));
    page->addChild(*defineDouble(descriptor, kParamBrightening, "Highlight / Brightening",
                                 "Scales positive lightness deltas (local brightening & specular glow).",
                                 1.0, 0.0, 2.0, 0.0, 2.0, 0.05, 2, colorTone));

    // ========================================================================
    // Group 2: Protection & Frequency (Collapsed by default; replaces old Advanced toggle)
    // ========================================================================
    auto* protection = descriptor.defineGroupParam("nrProtection");
    protection->setLabels("Protection & Frequency", "Protection & Frequency",
                          "Protection & Frequency");
    protection->setHint("Protects hue, chroma, shadows/highlights, limits overcorrection, "
                        "and balances low vs high spatial frequencies.");
    protection->setOpen(false);
    page->addChild(*protection);

    page->addChild(*defineDouble(
        descriptor, kParamChromaProtection, "Chroma Protection",
        "Suppresses both hue and saturation shifts uniformly across all hues (1.0 = luma-only).",
        0.0, 0.0, 1.0, 0.0, 1.0, 0.05, 2, protection));
    page->addChild(*defineDouble(
        descriptor, kParamHueProtection, "Hue Protection",
        "Preserves original hue angle while still allowing saturation changes.", 0.0, 0.0, 1.0,
        0.0, 1.0, 0.05, 2, protection));
    page->addChild(*defineDouble(
        descriptor, kParamDarkProtection, "Shadow Protection",
        "Attenuates neural corrections in deep shadows (L < 0.35) to prevent crushed blacks.", 0.0,
        0.0, 1.0, 0.0, 1.0, 0.05, 2, protection));
    page->addChild(*defineDouble(
        descriptor, kParamHighlightProtection, "Highlight Protection",
        "Attenuates neural corrections in bright highlights (L > 0.72) and near-clipped channels.",
        0.0, 0.0, 1.0, 0.0, 1.0, 0.05, 2, protection));
    page->addChild(*defineDouble(
        descriptor, kParamCompression, "Overcorrection Limit",
        "Soft-knee compression on large Oklab residual magnitudes to tame local artifacts.", 0.0,
        0.0, 1.0, 0.0, 1.0, 0.05, 2, protection));
    page->addChild(*defineDouble(
        descriptor, kParamLowFrequency, "Low Frequency",
        "Scales broad lighting/contrast changes separated by a 3x3 edge-aware filter.", 1.0, 0.0,
        2.0, 0.0, 2.0, 0.05, 2, protection));
    page->addChild(*defineDouble(
        descriptor, kParamHighFrequency, "High Frequency",
        "Scales fine texture/edge detail separated by a 3x3 edge-aware filter.", 1.0, 0.0, 2.0,
        0.0, 2.0, 0.05, 2, protection));

    // ========================================================================
    // Group 3: Neural Passes & Scale (Collapsed by default)
    // ========================================================================
    auto* neuralGroup = descriptor.defineGroupParam("nrNeuralPasses");
    neuralGroup->setLabels("Neural Passes & Scale", "Neural Passes & Scale",
                           "Neural Passes & Scale");
    neuralGroup->setHint("Controls DLSSNR inference resolution scale and 1-3 chained neural passes.");
    neuralGroup->setOpen(false);
    page->addChild(*neuralGroup);

    page->addChild(*defineChoice(
        descriptor, kParamPassCount, "Pass Count",
        "Number of chained DLSSNR passes. Pass-suffix caching avoids re-running unchanged passes.",
        0, {"1 Pass", "2 Passes", "3 Passes"}, neuralGroup));
    page->addChild(*defineInt(
        descriptor, kParamInferenceScale, "Inference Scale (%)",
        "Internal DLSSNR resolution percentage (Lanczos2 downsample + Catmull-Rom residual "
        "upsample). Lowering to 50-75% significantly accelerates 4K grading (min 256x144).",
        100, 25, 100, 25, 100, neuralGroup));

    // Pass 1 sub-group (unified 7-control order, Skin Structure default 0.0)
    auto* pass1 = descriptor.defineGroupParam("nrPass1Group");
    pass1->setLabels("Pass 1", "Pass 1", "Pass 1");
    pass1->setOpen(true);
    pass1->setParent(*neuralGroup);
    page->addChild(*pass1);
    page->addChild(*defineChoice(descriptor, kParamStyle, "Style",
                                 "DLSSNR internal style variant for Pass 1.", 0,
                                 {"Default", "Style 1", "Style 2"}, pass1));
    page->addChild(*defineDouble(descriptor, kParamIntensity, "Intensity",
                                 "Pass 1 overall neural intensity.", 1.0, 0.0, 2.0, 0.0, 2.0, 0.05,
                                 2, pass1));
    page->addChild(*defineDouble(descriptor, kParamLocalTone, "Local Tone",
                                 "Pass 1 local tone mapping strength.", 1.0, 0.0, 2.0, 0.0, 2.0,
                                 0.05, 2, pass1));
    page->addChild(*defineDouble(descriptor, kParamLocalStructure, "Local Structure",
                                 "Pass 1 local detail & structure strength.", 1.0, 0.0, 2.0, 0.0,
                                 2.0, 0.05, 2, pass1));
    page->addChild(*defineDouble(descriptor, kParamSkinStructure, "Skin Structure",
                                 "Pass 1 skin texture preservation (0.0 matches Magpie 0.6.14).",
                                 0.0, 0.0, 2.0, 0.0, 2.0, 0.05, 2, pass1));
    page->addChild(*defineBoolean(descriptor, kParamAutoMask, "Auto Mask",
                                  "Enable DLSSNR automatic semantic mask on Pass 1.", false, pass1));
    page->addChild(*defineBoolean(descriptor, kParamUiCorrection, "UI Correction",
                                  "Enable DLSSNR overlay/text preservation on Pass 1.", false,
                                  pass1));

    // Pass 2 & Pass 3 sub-groups (identical 7-control order, hidden unless enabled)
    for (int index = 2; index <= 3; ++index) {
        const std::string prefix = "nrPass" + std::to_string(index);
        const std::string label = "Pass " + std::to_string(index);
        auto* grp = descriptor.defineGroupParam(prefix + "Group");
        grp->setLabels(label, label, label);
        grp->setOpen(false);
        grp->setIsSecret(true);
        grp->setParent(*neuralGroup);
        page->addChild(*grp);
        auto* pStyle = defineChoice(descriptor, (prefix + "Style").c_str(), "Style",
                                    "DLSSNR style variant for this pass.", 0,
                                    {"Default", "Style 1", "Style 2"}, grp);
        auto* pInt = defineDouble(descriptor, (prefix + "Intensity").c_str(), "Intensity",
                                  "Pass overall neural intensity.", 1.0, 0.0, 2.0, 0.0, 2.0, 0.05,
                                  2, grp);
        auto* pTone = defineDouble(descriptor, (prefix + "Tone").c_str(), "Local Tone",
                                   "Pass local tone mapping strength.", 1.0, 0.0, 2.0, 0.0, 2.0,
                                   0.05, 2, grp);
        auto* pStruct = defineDouble(descriptor, (prefix + "Structure").c_str(), "Local Structure",
                                     "Pass local structure strength.", 1.0, 0.0, 2.0, 0.0, 2.0, 0.05,
                                     2, grp);
        auto* pSkin = defineDouble(descriptor, (prefix + "Skin").c_str(), "Skin Structure",
                                   "Pass skin structure strength.", 0.0, 0.0, 2.0, 0.0, 2.0, 0.05, 2,
                                   grp);
        auto* pMask = defineBoolean(descriptor, (prefix + "Mask").c_str(), "Auto Mask",
                                    "Enable automatic mask for this pass.", false, grp);
        auto* pUi = defineBoolean(descriptor, (prefix + "UiCorrection").c_str(), "UI Correction",
                                  "Enable UI/text preservation for this pass.", false, grp);
        for (OFX::ParamDescriptor* p :
             std::initializer_list<OFX::ParamDescriptor*>{pStyle, pInt, pTone, pStruct, pSkin, pMask,
                                                          pUi}) {
            p->setIsSecret(true);
            page->addChild(*p);
        }
    }

    // ========================================================================
    // Group 4: HDR Reference (Conditional on HDR Input Encoding, open when visible)
    // ========================================================================
    auto* hdr = descriptor.defineGroupParam("nrHdrControls");
    hdr->setLabels("HDR Reference", "HDR Reference", "HDR Reference");
    hdr->setHint("HDR proxy normalization parameters; shown only for PQ, HLG, or Linear spaces.");
    hdr->setOpen(true);
    hdr->setIsSecret(true);
    page->addChild(*hdr);

    auto* refWhite = defineDouble(descriptor, kParamReferenceWhite, "Reference White (nits)",
                                  "Diffuse white luminance in nits (linear 1.0 = this value).",
                                  203.0, 1.0, 1000.0, 80.0, 400.0, 1.0, 0, hdr);
    auto* peakNits = defineDouble(descriptor, kParamPeakNits, "Peak Luminance (nits)",
                                  "HDR proxy ceiling & HLG reference display peak (must be >= white).",
                                  1000.0, 100.0, 10000.0, 400.0, 4000.0, 10.0, 0, hdr);
    auto* paperScale = defineDouble(descriptor, kParamPaperWhite, "Paper-White Scale",
                                    "Exposure scale applied to the HDR proxy before DLSSNR.", 1.0,
                                    0.1, 8.0, 0.25, 4.0, 0.05, 2, hdr);
    auto* hdrStr = defineDouble(descriptor, kParamHdrTransfer, "HDR Strength",
                                "Scales the decoded neural residual added back to the HDR signal.",
                                1.0, 0.0, 1.0, 0.0, 1.0, 0.05, 2, hdr);
    for (OFX::ParamDescriptor* p :
         std::initializer_list<OFX::ParamDescriptor*>{refWhite, peakNits, paperScale, hdrStr}) {
        p->setIsSecret(true);
        page->addChild(*p);
    }

    // ========================================================================
    // Group 5: Motion & Anti-flicker (Merged, collapsed by default)
    // ========================================================================
    auto* motionAf = descriptor.defineGroupParam("nrMotionAf");
    motionAf->setLabels("Motion & Anti-flicker", "Motion & Anti-flicker", "Motion & Anti-flicker");
    motionAf->setHint("Optical flow motion guidance and temporal anti-flicker stabilization.");
    motionAf->setOpen(false);
    page->addChild(*motionAf);

    page->addChild(*defineChoice(
        descriptor, kParamFlowMethod, "Flow Method",
        "Internal optical flow estimator shared across all NR passes and Flow anti-flicker.", 3,
        {"None", "AMD FidelityFX", "NVIDIA Optical Flow", "Laminar DIS++", "Laminar CPM-LK"},
        motionAf));
    page->addChild(*defineChoice(
        descriptor, kParamAmdQuality, "AMD Flow Quality",
        "Performance runs half-resolution; Quality runs full-resolution FidelityFX optical flow.", 1,
        {"Performance", "Quality"}, motionAf));
    page->addChild(*defineChoice(
        descriptor, kParamNvidiaQuality, "NVIDIA Flow Quality",
        "Bidirectional NVOF with hardware cost confidence (4/FAST to 2/SLOW). Balanced (4/MEDIUM) matches Magpie 0.6.14.", 1,
        {"Performance", "Balanced", "Quality", "High Quality", "Highest Quality"}, motionAf));
    page->addChild(*defineChoice(
        descriptor, kParamLaminarQuality, "Laminar Flow Quality",
        "Project Laminar v0.5.0 optical flow preset (Fast / Balanced / Quality).", 2,
        {"Fast", "Balanced", "Quality"}, motionAf));

    // Fusion-only External MV controls (hidden on Edit/Color pages)
    page->addChild(*defineBoolean(
        descriptor, kParamExternalMotion, "External MV (Fusion)",
        "Use the Fusion MotionVectors input clip instead of internal optical flow.", false,
        motionAf));
    auto* extWarn = descriptor.defineStringParam(kParamExternalWarning);
    extWarn->setLabels("Status", "Status", "Status");
    extWarn->setStringType(OFX::eStringTypeLabel);
    extWarn->setDefault("");
    extWarn->setAnimates(false);
    extWarn->setEvaluateOnChange(false);
    extWarn->setIsSecret(true);
    extWarn->setParent(*motionAf);
    page->addChild(*extWarn);

    page->addChild(*defineChoice(descriptor, kParamExternalX, "MV X Channel",
                                 "Channel carrying horizontal motion.", 0, {"R", "G", "B", "A"},
                                 motionAf));
    page->addChild(*defineChoice(descriptor, kParamExternalY, "MV Y Channel",
                                 "Channel carrying vertical motion (must differ from X).", 1,
                                 {"R", "G", "B", "A"}, motionAf));
    page->addChild(*defineChoice(descriptor, kParamExternalUnits, "MV Units",
                                 "Pixel units or normalized UV (multiplied by frame width/height).",
                                 0, {"Pixels", "Normalized UV"}, motionAf));
    page->addChild(*defineBoolean(descriptor, kParamExternalYUp, "Positive Y Up",
                                  "Flip vertical sign for upward-positive motion vector generators.",
                                  false, motionAf));
    page->addChild(*defineDouble(descriptor, kParamExternalScaleX, "MV Scale X",
                                 "Horizontal multiplier for external motion vectors.", 1.0, -100.0,
                                 100.0, -4.0, 4.0, 0.05, 2, motionAf));
    page->addChild(*defineDouble(descriptor, kParamExternalScaleY, "MV Scale Y",
                                 "Vertical multiplier for external motion vectors.", 1.0, -100.0,
                                 100.0, -4.0, 4.0, 0.05, 2, motionAf));

    // Temporal Anti-flicker controls
    page->addChild(*defineChoice(
        descriptor, kParamAfMode, "Anti-flicker",
        "Temporally stabilizes the signed neural correction across sequential frames.", 0,
        {"Off", "Static", "Flow", "Flow+", "Low Frequency"}, motionAf));
    auto* afFlow = defineChoice(
        descriptor, kParamAfFlow, "AF Flow Provider",
        "Optical flow used by anti-flicker when NR Flow Method is None.", 2,
        {"AMD FidelityFX", "NVIDIA Optical Flow", "Laminar DIS++", "Laminar CPM-LK"}, motionAf);
    auto* afStr = defineDouble(descriptor, kParamAfStrength, "AF Strength",
                               "Blends temporal stabilization strength (0 = bypass).", 1.0, 0.0, 1.0,
                               0.0, 1.0, 0.05, 2, motionAf);
    auto* afResp = defineDouble(descriptor, kParamAfResponse, "AF Response (ms)",
                                "Temporal smoothing time constant in milliseconds.", 80.0, 5.0,
                                500.0, 10.0, 200.0, 5.0, 0, motionAf);
    auto* afFps = defineDouble(
        descriptor, kParamAfFrameRate, "Frame Rate Override",
        "0 uses host media FPS. Enter timeline FPS if the host omits frame rate metadata.", 0.0,
        0.0, 480.0, 0.0, 120.0, 0.01, 2, motionAf);
    afFps->setAnimates(false);
    for (OFX::ParamDescriptor* p :
         std::initializer_list<OFX::ParamDescriptor*>{afFlow, afStr, afResp, afFps}) {
        p->setIsSecret(true);
        page->addChild(*p);
    }

    // ========================================================================
    // Group 6: Compare & Diagnostics (Collapsed by default)
    // ========================================================================
    auto* compare = descriptor.defineGroupParam("nrDiagnostics");
    compare->setLabels("Compare & Diagnostics", "Compare & Diagnostics", "Compare & Diagnostics");
    compare->setHint("Before/after comparison, Magpie 0.6.14 residual diagnostics, and runtime controls.");
    compare->setOpen(false);
    page->addChild(*compare);

    page->addChild(*defineChoice(
        descriptor, kParamOutputView, "Output View",
        "Processed shows final output; Split View enables an interactive draggable wipe bar "
        "in the Resolve Viewer.",
        0, {"Processed", "Difference x10", "Split View", "Original"}, compare));
    auto* splitPos = defineDouble(
        descriptor, kParamSplitPosition, "Split Position",
        "Horizontal wipe position (0 = full processed, 1 = full original). Also draggable directly "
        "in the Resolve Viewer when Split View is active.",
        0.5, 0.0, 1.0, 0.0, 1.0, 0.01, 2, compare);
    splitPos->setIsSecret(true);
    page->addChild(*splitPos);

    page->addChild(*defineChoice(
        descriptor, kParamDiagnosticView, "Residual Diagnostic",
        "Inspect internal residual and protection maps (Magpie 0.6.14). Automatically bypasses "
        "anti-flicker while active.",
        0,
        {"Off", "Raw Residual", "Controlled Residual", "Lightness Delta", "Chroma Delta",
         "Protection Weight", "Gamut Scale", "Compression Scale"},
        compare));
    page->addChild(*defineBoolean(
        descriptor, kParamPremultiplied, "Premultiplied Alpha",
        "Force unpremultiply/repremultiply for alpha-keyed footage if host metadata is absent.",
        false, compare));

    auto* statusLabel = descriptor.defineStringParam(kParamRuntimeStatus);
    statusLabel->setLabels("Runtime Status", "Runtime Status", "Runtime Status");
    statusLabel->setStringType(OFX::eStringTypeLabel);
    statusLabel->setDefault("Standby · DLSSNR");
    statusLabel->setAnimates(false);
    statusLabel->setEvaluateOnChange(false);
    statusLabel->setParent(*compare);
    page->addChild(*statusLabel);

    page->addChild(*defineBoolean(descriptor, kParamEnabled, "Enable NR",
                                  "Master bypass switch for DLSS Neural Video processing.", true,
                                  compare));
    auto* resetBtn = descriptor.definePushButtonParam(kParamReset);
    resetBtn->setLabels("Reset History", "Reset History", "Reset History");
    resetBtn->setHint("Clears DLSSNR, pass cache, optical flow, and anti-flicker temporal history.");
    resetBtn->setParent(*compare);
    page->addChild(*resetBtn);

    // ========================================================================
    // Secret Legacy Compatibility Parameters (Option A: hidden from UI, preserved for project load)
    // ========================================================================
    auto retain = [](OFX::ParamDescriptor* p) {
        p->setIsSecret(true);
        p->setEnabled(false);
    };
    retain(defineChoice(descriptor, kParamLegacyInputEncoding, "Legacy Input Encoding",
                        "Legacy v0.4 encoding migrated automatically", 0,
                        {"sRGB (default)", "sRGB", "Linear Rec.709", "Rec.2020 PQ", "Rec.709 2.4",
                         "Rec.2020 HLG", "Linear Rec.2020"}));
    retain(defineChoice(descriptor, kParamLegacyPreset, "Legacy NR Preset", "Legacy v0.4 preset", 0,
                        {"Preset #1", "Preset #2", "Preset #3"}));
    retain(defineChoice(descriptor, "nrPass2Preset", "Legacy Pass 2 Preset", "Legacy v0.4 preset",
                        0, {"Preset #1", "Preset #2", "Preset #3"}));
    retain(defineChoice(descriptor, "nrPass3Preset", "Legacy Pass 3 Preset", "Legacy v0.4 preset",
                        0, {"Preset #1", "Preset #2", "Preset #3"}));
    retain(defineBoolean(descriptor, kParamLegacyAdvanced, "Legacy Advanced Toggle",
                         "Replaced by Protection & Frequency group", false));
    auto* legacyStatus = descriptor.defineStringParam(kParamLegacyMotionStatus);
    legacyStatus->setStringType(OFX::eStringTypeSingleLine);
    legacyStatus->setDefault("");
    legacyStatus->setAnimates(false);
    legacyStatus->setEvaluateOnChange(false);
    retain(legacyStatus);

    retain(defineChoice(descriptor, "nrHistoryStartMode", "Saved History Start",
                        "Unused saved value", 0, {"Source Start", "Manual Start"}));
    retain(defineDouble(descriptor, "nrHistoryStartFrame", "Saved Start Frame",
                        "Unused saved value", 0, -1000000, 1000000, -1000000, 1000000, 1, 0));
    retain(defineChoice(descriptor, kParamLegacyGuidanceMode, "Saved Guidance",
                        "Unused saved value", 0, {"Zero", "Motion", "Depth", "Available"}));
    retain(defineChoice(descriptor, kParamLegacyDepthConvention, "Saved Depth",
                        "Unused saved value", 0, {"Input", "Normal", "Inverted"}));
    retain(defineDouble(descriptor, kParamLegacyMotionScaleX, "Saved Motion X",
                        "Unused saved value", 1, -4, 4, -4, 4, 0.01, 2));
    retain(defineDouble(descriptor, kParamLegacyMotionScaleY, "Saved Motion Y",
                        "Unused saved value", 1, -4, 4, -4, 4, 0.01, 2));
    retain(defineBoolean(descriptor, kParamLegacyGuidanceFlag, "Saved Display Flag",
                         "Unused saved value", false));

    resolve_dlss5::writeDiagnosticLog("OFX parameter context description completed");
} catch (const std::exception& error) {
    resolve_dlss5::writeDiagnosticLog(std::string("OFX parameter context exception: ") +
                                      error.what());
    throw;
}

OFX::ImageEffect* ResolveDlss5PluginFactory::createInstance(OfxImageEffectHandle handle,
                                                            OFX::ContextEnum context) {
    return new ResolveDlss5Plugin(handle, context);
}

void OFX::Plugin::getPluginIDs(PluginFactoryArray& factories) {
    static ResolveDlss5PluginFactory factory;
    factories.push_back(&factory);
}
