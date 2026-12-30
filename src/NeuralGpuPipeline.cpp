// SPDX-License-Identifier: GPL-3.0-only
#include "NeuralGpuPipeline.h"

#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <string>

#include "GpuResourcePool.h"
#include "Neural_ApplyOutputView.h"
#include "Neural_CompositeToHostVertical.h"
#include "Neural_CopyMotionTexToBuffer.h"
#include "Neural_DensifyNvofToMotion.h"
#include "Neural_DownsampleColorHorizontal.h"
#include "Neural_DownsampleColorVertical.h"
#include "Neural_DownsampleGuidance.h"
#include "Neural_EncodeHostToProxy.h"
#include "Neural_HashBufferReduce.h"
#include "Neural_PackProxyToLinearRgba8.h"
#include "Neural_PrepareResidual.h"
#include "Neural_PrepareTemporalInput.h"
#include "Neural_UpsampleResidualHorizontal.h"

namespace resolve_dlss5 {
namespace {
using Microsoft::WRL::ComPtr;

constexpr std::uint32_t kNeuralFlagAddDeltaMode = 1u << 0;
constexpr std::uint32_t kNeuralFlagIsFlowPlus = 1u << 1;
constexpr std::uint32_t kNeuralFlagDirectComposite = 1u << 2;
constexpr std::uint32_t kNeuralFlagHdrProxyResidual = 1u << 3;
constexpr std::uint32_t kNeuralFlagNvofBidir = 1u << 4;
constexpr std::uint32_t kNeuralFlagNvofHasCost = 1u << 5;
constexpr std::uint32_t kNeuralFlagNvofWriteFull = 1u << 6;
constexpr std::uint32_t kNeuralFlagNvofFullOnly = 1u << 7;

void checkHr(HRESULT hr, const char* op) {
    if (FAILED(hr)) {
        throw std::runtime_error(std::string(op) + " failed (HRESULT " + std::to_string(hr) + ")");
    }
}

bool isHdrEncoding(InputEncoding e) noexcept {
    return e == InputEncoding::LinearScRgb || e == InputEncoding::Pq || e == InputEncoding::Hlg ||
           e == InputEncoding::LinearRec2020;
}

struct alignas(16) NeuralConstants {
    std::uint32_t sourceWidth = 0;
    std::uint32_t sourceHeight = 0;
    std::uint32_t targetWidth = 0;
    std::uint32_t targetHeight = 0;

    std::uint32_t inputEncoding = 0;
    std::uint32_t premultiplied = 0;
    std::uint32_t flipY = 1;
    std::uint32_t writeGuide = 0;

    float referenceWhiteNits = 203.0f;
    float peakNits = 1000.0f;
    float paperWhiteScale = 1.0f;
    float hdrTransferStrength = 1.0f;

    float residualMultiplier = 1.0f;
    float residualSaturation = 1.0f;
    float residualLightness = 1.0f;
    float shadowStructureMultiplier = 1.0f;

    float reflectionGlowMultiplier = 1.0f;
    float midtoneStrength = 1.0f;
    float hueProtection = 0.0f;
    float chromaProtection = 0.0f;

    float darkProtection = 0.0f;
    float highlightProtection = 0.0f;
    float localCompression = 0.0f;
    float lowFrequencyGain = 1.0f;

    float detailGain = 1.0f;
    std::uint32_t debugView = 0;
    std::uint32_t outputView = 0;
    float outputMix = 1.0f;

    float splitPosition = 0.5f;
    std::uint32_t hasConfidence = 0;
    std::uint32_t hasMotion = 0;
    std::uint32_t flags = 0;

    float hdrPeakScale = 1.0f;
    float hdrLogPeakDenom = 0.69314718f;
    float hdrInvLogPeakDenom = 1.44269504f;
    float hdrHiEnd = 1.05f;
};
static_assert(sizeof(NeuralConstants) == 144);
static_assert(sizeof(NeuralConstants) % 16 == 0);

NeuralConstants buildConstants(int sw, int sh, int tw, int th, const Feature18Settings& s,
                               const NeuralPostOptions& o, bool hasMotion = false,
                               bool hasConfidence = false, std::uint32_t flags = 0) noexcept {
    NeuralConstants c{};
    c.sourceWidth = static_cast<std::uint32_t>(sw);
    c.sourceHeight = static_cast<std::uint32_t>(sh);
    c.targetWidth = static_cast<std::uint32_t>(tw);
    c.targetHeight = static_cast<std::uint32_t>(th);
    c.inputEncoding = static_cast<std::uint32_t>(s.inputEncoding);
    c.premultiplied = s.premultiplied ? 1u : 0u;
    c.flipY = o.flipY ? 1u : 0u;
    c.writeGuide = o.writeGuide ? 1u : 0u;
    c.referenceWhiteNits = s.referenceWhiteNits;
    c.peakNits = s.peakNits;
    c.paperWhiteScale = s.paperWhiteScale;
    c.hdrTransferStrength = s.hdrTransferStrength;
    c.residualMultiplier = s.detail.strength;
    c.residualSaturation = s.detail.chroma;
    c.residualLightness = s.detail.lightness;
    c.shadowStructureMultiplier = s.detail.darkening;
    c.reflectionGlowMultiplier = s.detail.brightening;
    c.midtoneStrength = s.detail.midtone;
    c.hueProtection = s.detail.hueProtection;
    c.chromaProtection = s.detail.chromaProtection;
    c.darkProtection = s.detail.darkProtection;
    c.highlightProtection = s.detail.highlightProtection;
    c.localCompression = s.detail.compression;
    c.lowFrequencyGain = s.detail.lowFrequency;
    c.detailGain = s.detail.highFrequency;
    c.debugView = static_cast<std::uint32_t>(s.detail.diagnosticView);
    c.outputView = static_cast<std::uint32_t>(o.outputView);
    c.outputMix = std::clamp(o.outputMix, 0.0f, 1.0f);
    c.splitPosition = std::clamp(o.splitPosition, 0.0f, 1.0f);
    c.hasConfidence = hasConfidence ? 1u : 0u;
    c.hasMotion = hasMotion ? 1u : 0u;
    c.flags = flags;

    const float refWhite = std::max(s.referenceWhiteNits, 1.0f);
    const float peakScale = std::clamp((s.peakNits / refWhite) * s.paperWhiteScale, 1.0f, 125.0f);
    constexpr float shoulder = 1.0f;
    const float logDenom = std::log(1.0f + peakScale / shoulder);
    c.hdrPeakScale = peakScale;
    c.hdrLogPeakDenom = logDenom;
    c.hdrInvLogPeakDenom = logDenom > 0.0f ? (1.0f / logDenom) : 0.0f;
    c.hdrHiEnd = std::max(1.05f, std::cbrt(peakScale));
    return c;
}

D3D12_RESOURCE_DESC texDesc(int w, int h, DXGI_FORMAT fmt) noexcept {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = static_cast<UINT64>(w);
    d.Height = static_cast<UINT>(h);
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return d;
}

D3D12_RESOURCE_DESC bufDesc(UINT64 bytes, bool uav) noexcept {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return d;
}

D3D12_RESOURCE_BARRIER barrier(ID3D12Resource* res, D3D12_RESOURCE_STATES before,
                               D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

D3D12_RESOURCE_BARRIER uavBarrier(ID3D12Resource* res) noexcept {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = res;
    return b;
}

}  // namespace

struct NeuralGpuPipeline::Impl {
    ComPtr<ID3D12Device> device;
    std::shared_ptr<GpuResourcePool> pool;
    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT descriptorSize = 0;
    UINT nextDescriptor = 0;
    static constexpr UINT kMaxDescriptors = 4096;

    ComPtr<ID3D12PipelineState> psoEncode;
    ComPtr<ID3D12PipelineState> psoDsVert;
    ComPtr<ID3D12PipelineState> psoDsHoriz;
    ComPtr<ID3D12PipelineState> psoDsGuidance;
    ComPtr<ID3D12PipelineState> psoPrepareResidual;
    ComPtr<ID3D12PipelineState> psoUpHoriz;
    ComPtr<ID3D12PipelineState> psoCompositeVert;
    ComPtr<ID3D12PipelineState> psoApplyView;
    ComPtr<ID3D12PipelineState> psoHashReduce;
    ComPtr<ID3D12PipelineState> psoPackProxy;
    ComPtr<ID3D12PipelineState> psoDensifyNvof;
    ComPtr<ID3D12PipelineState> psoPrepareTemporal;
    ComPtr<ID3D12PipelineState> psoCopyMotion;

    // Scratch textures for downsample / residual / upsample
    int dsSW = 0, dsTH = 0;
    int resSW = 0, resSH = 0, resTW = 0, resTH = 0;
    GpuResourcePool::Lease dsIntermediate;     // SourceExtent.x x TargetExtent.y FP16
    GpuResourcePool::Lease controlledResidual; // TargetExtent FP16
    GpuResourcePool::Lease horizResidual;      // SourceExtent.x x TargetExtent.y FP16
    GpuResourcePool::Lease dummySrvBuffer;     // 64-byte fallback SRV (never bound as UAV)
    GpuResourcePool::Lease dummyUavBuffer;     // 64-byte fallback UAV (never bound as SRV)
    GpuResourcePool::Lease dummyTex;           // 1x1 FP16 fallback RWTexture2D UAV
    GpuResourcePool::Lease zeroHashUpload;     // 32-byte zero buffer for clearing HashOut

    void init(ID3D12Device* dev, std::shared_ptr<GpuResourcePool> resourcePool) {
        device = dev;
        pool = std::move(resourcePool);
        descriptorSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
        heapDesc.NumDescriptors = kMaxDescriptors;
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        checkHr(device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&heap)), "Neural descriptor heap");

        // Root signature (38 DWORDs <= 64 DWORD limit):
        // [0] 32-bit constants (36 dwords = 144 bytes) at b0
        // [1] SRV table: t0..t3 (4 descriptors)
        // [2] UAV table: u0..u1 (2 descriptors)
        D3D12_DESCRIPTOR_RANGE srvRange{};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 4;
        srvRange.BaseShaderRegister = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_DESCRIPTOR_RANGE uavRange{};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 2;
        uavRange.BaseShaderRegister = 0;
        uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        std::array<D3D12_ROOT_PARAMETER, 3> params{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.Num32BitValues = sizeof(NeuralConstants) / 4;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &uavRange;

        D3D12_ROOT_SIGNATURE_DESC sigDesc{};
        sigDesc.NumParameters = static_cast<UINT>(params.size());
        sigDesc.pParameters = params.data();

        ComPtr<ID3DBlob> blob, err;
        checkHr(D3D12SerializeRootSignature(&sigDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err),
                "Neural root sig serialize");
        checkHr(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                            IID_PPV_ARGS(&rootSig)),
                "Neural root sig create");

        auto makePso = [&](const void* code, std::size_t size, ComPtr<ID3D12PipelineState>& out) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC p{};
            p.pRootSignature = rootSig.Get();
            p.CS = {code, size};
            checkHr(device->CreateComputePipelineState(&p, IID_PPV_ARGS(&out)), "Neural PSO");
        };
        makePso(kNeural_EncodeHostToProxy_Bytecode, sizeof(kNeural_EncodeHostToProxy_Bytecode), psoEncode);
        makePso(kNeural_DownsampleColorVertical_Bytecode, sizeof(kNeural_DownsampleColorVertical_Bytecode), psoDsVert);
        makePso(kNeural_DownsampleColorHorizontal_Bytecode, sizeof(kNeural_DownsampleColorHorizontal_Bytecode), psoDsHoriz);
        makePso(kNeural_DownsampleGuidance_Bytecode, sizeof(kNeural_DownsampleGuidance_Bytecode), psoDsGuidance);
        makePso(kNeural_PrepareResidual_Bytecode, sizeof(kNeural_PrepareResidual_Bytecode), psoPrepareResidual);
        makePso(kNeural_UpsampleResidualHorizontal_Bytecode, sizeof(kNeural_UpsampleResidualHorizontal_Bytecode), psoUpHoriz);
        makePso(kNeural_CompositeToHostVertical_Bytecode, sizeof(kNeural_CompositeToHostVertical_Bytecode), psoCompositeVert);
        makePso(kNeural_ApplyOutputView_Bytecode, sizeof(kNeural_ApplyOutputView_Bytecode), psoApplyView);
        makePso(kNeural_HashBufferReduce_Bytecode, sizeof(kNeural_HashBufferReduce_Bytecode), psoHashReduce);
        makePso(kNeural_PackProxyToLinearRgba8_Bytecode, sizeof(kNeural_PackProxyToLinearRgba8_Bytecode), psoPackProxy);
        makePso(kNeural_DensifyNvofToMotion_Bytecode, sizeof(kNeural_DensifyNvofToMotion_Bytecode), psoDensifyNvof);
        makePso(kNeural_PrepareTemporalInput_Bytecode, sizeof(kNeural_PrepareTemporalInput_Bytecode), psoPrepareTemporal);
        makePso(kNeural_CopyMotionTexToBuffer_Bytecode, sizeof(kNeural_CopyMotionTexToBuffer_Bytecode), psoCopyMotion);

        dummySrvBuffer = pool->acquire(bufDesc(64, false), D3D12_HEAP_TYPE_DEFAULT,
                                       D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        dummyUavBuffer = pool->acquire(bufDesc(64, true), D3D12_HEAP_TYPE_DEFAULT,
                                       D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);
        dummyTex = pool->acquire(texDesc(1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT),
                                 D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_NONE,
                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        zeroHashUpload = pool->acquire(bufDesc(32, false), D3D12_HEAP_TYPE_UPLOAD,
                                       D3D12_HEAP_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* p = nullptr;
        D3D12_RANGE noRead{0, 0};
        checkHr(zeroHashUpload.get()->Map(0, &noRead, &p), "Map zeroHashUpload");
        std::memset(p, 0, 32);
        zeroHashUpload.get()->Unmap(0, nullptr);
    }

    void ensureDownsampleScratch(int sw, int th) {
        if (dsSW == sw && dsTH == th && dsIntermediate.get()) {
            return;
        }
        dsIntermediate = {};
        dsSW = 0;
        dsTH = 0;
        auto newDs = pool->acquire(texDesc(sw, th, DXGI_FORMAT_R16G16B16A16_FLOAT),
                                   D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_NONE,
                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        dsIntermediate = std::move(newDs);
        dsSW = sw;
        dsTH = th;
    }

    void ensureResidualScratch(int sw, int sh, int tw, int th, bool needsUpsample) {
        if (resSW == sw && resSH == sh && resTW == tw && resTH == th &&
            controlledResidual.get() && (!needsUpsample || horizResidual.get())) {
            return;
        }
        controlledResidual = {};
        horizResidual = {};
        resSW = resSH = resTW = resTH = 0;
        auto newControlled = pool->acquire(texDesc(tw, th, DXGI_FORMAT_R16G16B16A16_FLOAT),
                                           D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_NONE,
                                           D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        GpuResourcePool::Lease newHoriz;
        if (needsUpsample) {
            newHoriz = pool->acquire(texDesc(sw, th, DXGI_FORMAT_R16G16B16A16_FLOAT),
                                     D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_FLAG_NONE,
                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        controlledResidual = std::move(newControlled);
        horizResidual = std::move(newHoriz);
        resSW = sw;
        resSH = sh;
        resTW = tw;
        resTH = th;
    }

    UINT allocBlock(UINT count) {
        if (nextDescriptor + count > kMaxDescriptors) nextDescriptor = 0;
        UINT base = nextDescriptor;
        nextDescriptor += count;
        return base;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle(UINT idx) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(idx) * descriptorSize;
        return h;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle(UINT idx) const {
        D3D12_GPU_DESCRIPTOR_HANDLE h = heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(idx) * descriptorSize;
        return h;
    }

    void createBufSrv(UINT slot, ID3D12Resource* res, UINT stride, UINT count) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.Buffer.NumElements = count;
        d.Buffer.StructureByteStride = stride;
        device->CreateShaderResourceView(res, &d, cpuHandle(slot));
    }

    void createTexSrv(UINT slot, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Format = fmt;
        d.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(res, &d, cpuHandle(slot));
    }

    void createBufUav(UINT slot, ID3D12Resource* res, UINT stride, UINT count) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.Buffer.NumElements = count;
        d.Buffer.StructureByteStride = stride;
        device->CreateUnorderedAccessView(res, nullptr, &d, cpuHandle(slot));
    }

    void createRawBufUav(UINT slot, ID3D12Resource* res, UINT numDwords) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.Buffer.NumElements = numDwords;
        d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(res, nullptr, &d, cpuHandle(slot));
    }

    void createTexUav(UINT slot, ID3D12Resource* res, DXGI_FORMAT fmt) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        d.Format = fmt;
        device->CreateUnorderedAccessView(res, nullptr, &d, cpuHandle(slot));
    }

    void bindAndDispatch(ID3D12GraphicsCommandList* cmd, ID3D12PipelineState* pso,
                         const NeuralConstants& c, UINT srvBase, UINT uavBase, UINT gx, UINT gy) {
        ID3D12DescriptorHeap* heaps[]{heap.Get()};
        cmd->SetDescriptorHeaps(1, heaps);
        cmd->SetComputeRootSignature(rootSig.Get());
        cmd->SetPipelineState(pso);
        cmd->SetComputeRoot32BitConstants(0, sizeof(NeuralConstants) / 4, &c, 0);
        cmd->SetComputeRootDescriptorTable(1, gpuHandle(srvBase));
        cmd->SetComputeRootDescriptorTable(2, gpuHandle(uavBase));
        cmd->Dispatch(gx, gy, 1);
    }
};

NeuralGpuPipeline::NeuralGpuPipeline(ID3D12Device* device, std::shared_ptr<GpuResourcePool> pool)
    : impl_(std::make_unique<Impl>()) {
    impl_->init(device, std::move(pool));
}

NeuralGpuPipeline::~NeuralGpuPipeline() = default;

void NeuralGpuPipeline::recordEncodeHostToProxy(ID3D12GraphicsCommandList* cmd,
                                                ID3D12Resource* hostInputBuffer,
                                                ID3D12Resource* proxyFullTex,
                                                ID3D12Resource* guideOutBuffer, int sourceWidth,
                                                int sourceHeight, const Feature18Settings& settings,
                                                const NeuralPostOptions& opts) {
    const UINT pixels = static_cast<UINT>(sourceWidth) * static_cast<UINT>(sourceHeight);
    const UINT base = impl_->allocBlock(6);
    impl_->createBufSrv(base + 0, hostInputBuffer, 16, pixels);
    impl_->createBufSrv(base + 1, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createTexUav(base + 4, proxyFullTex, proxyFullTex->GetDesc().Format);
    impl_->createBufUav(base + 5, guideOutBuffer ? guideOutBuffer : impl_->dummyUavBuffer.get(), 4,
                        guideOutBuffer ? pixels : 1);

    NeuralPostOptions localOpts = opts;
    localOpts.writeGuide = opts.writeGuide && (guideOutBuffer != nullptr);
    const auto c = buildConstants(sourceWidth, sourceHeight, sourceWidth, sourceHeight, settings,
                                  localOpts);
    impl_->bindAndDispatch(cmd, impl_->psoEncode.Get(), c, base, base + 4,
                           static_cast<UINT>((sourceWidth + 7) / 8),
                           static_cast<UINT>((sourceHeight + 7) / 8));
    const auto uav = uavBarrier(proxyFullTex);
    cmd->ResourceBarrier(1, &uav);
}

void NeuralGpuPipeline::recordDownsampleColor(ID3D12GraphicsCommandList* cmd,
                                              ID3D12Resource* proxyFullTex,
                                              ID3D12Resource* reducedColorTex, int sourceWidth,
                                              int sourceHeight, int targetWidth, int targetHeight) {
    impl_->ensureDownsampleScratch(sourceWidth, targetHeight);
    const Feature18Settings dummySettings{};
    const NeuralPostOptions dummyOpts{};
    const auto c =
        buildConstants(sourceWidth, sourceHeight, targetWidth, targetHeight, dummySettings, dummyOpts);

    // Vertical: SourceExtent.x x TargetExtent.y
    {
        const UINT base = impl_->allocBlock(6);
        impl_->createTexSrv(base + 0, proxyFullTex, proxyFullTex->GetDesc().Format);
        impl_->createBufSrv(base + 1, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createTexUav(base + 4, impl_->dsIntermediate.get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);
        impl_->bindAndDispatch(cmd, impl_->psoDsVert.Get(), c, base, base + 4,
                               static_cast<UINT>((sourceWidth + 7) / 8),
                               static_cast<UINT>((targetHeight + 7) / 8));
    }
    const auto toSrv = barrier(impl_->dsIntermediate.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    cmd->ResourceBarrier(1, &toSrv);

    // Horizontal: TargetExtent.x x TargetExtent.y
    {
        const UINT base = impl_->allocBlock(6);
        impl_->createTexSrv(base + 0, impl_->dsIntermediate.get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        impl_->createBufSrv(base + 1, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createTexUav(base + 4, reducedColorTex, reducedColorTex->GetDesc().Format);
        impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);
        impl_->bindAndDispatch(cmd, impl_->psoDsHoriz.Get(), c, base, base + 4,
                               static_cast<UINT>((targetWidth + 7) / 8),
                               static_cast<UINT>((targetHeight + 7) / 8));
    }
    D3D12_RESOURCE_BARRIER restore[2]{
        barrier(impl_->dsIntermediate.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        uavBarrier(reducedColorTex),
    };
    cmd->ResourceBarrier(2, restore);
}

void NeuralGpuPipeline::recordDownsampleGuidance(ID3D12GraphicsCommandList* cmd,
                                                 ID3D12Resource* motionBuffer,
                                                 ID3D12Resource* confidenceBuffer,
                                                 ID3D12Resource* motionOutTex, int sourceWidth,
                                                 int sourceHeight, int targetWidth,
                                                 int targetHeight, bool hasMotion,
                                                 bool hasConfidence) {
    const UINT pixels = static_cast<UINT>(sourceWidth) * static_cast<UINT>(sourceHeight);
    const UINT base = impl_->allocBlock(6);
    impl_->createBufSrv(base + 0, hasMotion && motionBuffer ? motionBuffer : impl_->dummySrvBuffer.get(),
                        8, hasMotion && motionBuffer ? pixels : 1);
    impl_->createBufSrv(base + 1,
                        hasConfidence && confidenceBuffer ? confidenceBuffer : impl_->dummySrvBuffer.get(),
                        4, hasConfidence && confidenceBuffer ? pixels : 1);
    impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createTexUav(base + 4, motionOutTex, motionOutTex->GetDesc().Format);
    impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);

    const Feature18Settings dummySettings{};
    const NeuralPostOptions dummyOpts{};
    const auto c = buildConstants(sourceWidth, sourceHeight, targetWidth, targetHeight, dummySettings,
                                  dummyOpts, hasMotion && motionBuffer != nullptr,
                                  hasConfidence && confidenceBuffer != nullptr);
    impl_->bindAndDispatch(cmd, impl_->psoDsGuidance.Get(), c, base, base + 4,
                           static_cast<UINT>((targetWidth + 7) / 8),
                           static_cast<UINT>((targetHeight + 7) / 8));
    const auto uav = uavBarrier(motionOutTex);
    cmd->ResourceBarrier(1, &uav);
}

void NeuralGpuPipeline::recordDetailAndComposite(
    ID3D12GraphicsCommandList* cmd, ID3D12Resource* hostInputBuffer, ID3D12Resource* proxyFullTex,
    ID3D12Resource* reducedColorTex, ID3D12Resource* reducedDenoisedTex,
    ID3D12Resource* hostOutputBuffer, int sourceWidth, int sourceHeight, int targetWidth,
    int targetHeight, const Feature18Settings& settings, const NeuralPostOptions& opts) {
    const UINT pixels = static_cast<UINT>(sourceWidth) * static_cast<UINT>(sourceHeight);
    const bool needsUpsample = (sourceWidth != targetWidth) || (sourceHeight != targetHeight);
    const bool directComposite =
        !needsUpsample && settings.detail.diagnosticView == DiagnosticView::Off;

    // Single-pass direct composite fast path at 100% scale (non-debug):
    // skips ControlledResidual scratch allocation, UpsampleResidualHorizontal, and CompositeToHostVertical.
    if (directComposite) {
        if (impl_->controlledResidual.get() || impl_->horizResidual.get()) {
            impl_->controlledResidual = {};
            impl_->horizResidual = {};
            impl_->resSW = impl_->resSH = impl_->resTW = impl_->resTH = 0;
        }
        const auto c = buildConstants(sourceWidth, sourceHeight, targetWidth, targetHeight,
                                      settings, opts, false, false, kNeuralFlagDirectComposite);
        const UINT base = impl_->allocBlock(6);
        impl_->createTexSrv(base + 0, reducedColorTex, reducedColorTex->GetDesc().Format);
        impl_->createTexSrv(base + 1, reducedDenoisedTex, reducedDenoisedTex->GetDesc().Format);
        impl_->createBufSrv(base + 2, hostInputBuffer, 16, pixels);
        impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createTexUav(base + 4, impl_->dummyTex.get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        impl_->createBufUav(base + 5, hostOutputBuffer, 16, pixels);
        impl_->bindAndDispatch(cmd, impl_->psoPrepareResidual.Get(), c, base, base + 4,
                               static_cast<UINT>((sourceWidth + 7) / 8),
                               static_cast<UINT>((sourceHeight + 7) / 8));
        const auto uav = uavBarrier(hostOutputBuffer);
        cmd->ResourceBarrier(1, &uav);
        return;
    }

    impl_->ensureResidualScratch(sourceWidth, sourceHeight, targetWidth, targetHeight, needsUpsample);
    const std::uint32_t resFlags =
        (needsUpsample && isHdrEncoding(settings.inputEncoding)) ? kNeuralFlagHdrProxyResidual : 0u;
    const auto c = buildConstants(sourceWidth, sourceHeight, targetWidth, targetHeight, settings,
                                  opts, false, false, resFlags);

    // 1. PrepareResidual @ TargetExtent
    {
        const UINT base = impl_->allocBlock(6);
        impl_->createTexSrv(base + 0, reducedColorTex, reducedColorTex->GetDesc().Format);
        impl_->createTexSrv(base + 1, reducedDenoisedTex, reducedDenoisedTex->GetDesc().Format);
        impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createTexUav(base + 4, impl_->controlledResidual.get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);
        impl_->bindAndDispatch(cmd, impl_->psoPrepareResidual.Get(), c, base, base + 4,
                               static_cast<UINT>((targetWidth + 7) / 8),
                               static_cast<UINT>((targetHeight + 7) / 8));
    }

    ID3D12Resource* horizSrc = impl_->controlledResidual.get();
    if (needsUpsample) {
        const auto toSrv =
            barrier(impl_->controlledResidual.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &toSrv);

        // 2. UpsampleResidualHorizontal @ SourceExtent.x x TargetExtent.y
        const UINT base = impl_->allocBlock(6);
        impl_->createTexSrv(base + 0, impl_->controlledResidual.get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        impl_->createBufSrv(base + 1, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createTexUav(base + 4, impl_->horizResidual.get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
        impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);
        impl_->bindAndDispatch(cmd, impl_->psoUpHoriz.Get(), c, base, base + 4,
                               static_cast<UINT>((sourceWidth + 7) / 8),
                               static_cast<UINT>((targetHeight + 7) / 8));

        const auto hToSrv =
            barrier(impl_->horizResidual.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &hToSrv);
        horizSrc = impl_->horizResidual.get();
    } else {
        const auto toSrv =
            barrier(impl_->controlledResidual.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &toSrv);
    }

    // 3. CompositeToHostVertical @ SourceExtent
    {
        const UINT base = impl_->allocBlock(6);
        impl_->createBufSrv(base + 0, hostInputBuffer, 16, pixels);
        impl_->createTexSrv(base + 1, proxyFullTex, proxyFullTex->GetDesc().Format);
        impl_->createTexSrv(base + 2, horizSrc, DXGI_FORMAT_R16G16B16A16_FLOAT);
        impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
        impl_->createBufUav(base + 4, hostOutputBuffer, 16, pixels);
        impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);
        impl_->bindAndDispatch(cmd, impl_->psoCompositeVert.Get(), c, base, base + 4,
                               static_cast<UINT>((sourceWidth + 7) / 8),
                               static_cast<UINT>((sourceHeight + 7) / 8));
    }

    // Restore scratch states to UNORDERED_ACCESS
    if (needsUpsample) {
        D3D12_RESOURCE_BARRIER restore[3]{
            barrier(impl_->controlledResidual.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            barrier(impl_->horizResidual.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            uavBarrier(hostOutputBuffer),
        };
        cmd->ResourceBarrier(3, restore);
    } else {
        D3D12_RESOURCE_BARRIER restore[2]{
            barrier(impl_->controlledResidual.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            uavBarrier(hostOutputBuffer),
        };
        cmd->ResourceBarrier(2, restore);
    }
}

void NeuralGpuPipeline::recordApplyOutputView(ID3D12GraphicsCommandList* cmd,
                                              ID3D12Resource* hostOriginalBuffer,
                                              ID3D12Resource* hostProcessedBuffer,
                                              ID3D12Resource* hostOutputBuffer, int sourceWidth,
                                              int sourceHeight, const NeuralPostOptions& opts,
                                              bool addDeltaMode) {
    const UINT pixels = static_cast<UINT>(sourceWidth) * static_cast<UINT>(sourceHeight);
    const UINT base = impl_->allocBlock(6);
    impl_->createBufSrv(base + 0, hostOriginalBuffer, 16, pixels);
    impl_->createBufSrv(base + 1, hostProcessedBuffer, 16, pixels);
    impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufUav(base + 4, hostOutputBuffer, 16, pixels);
    impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);

    const Feature18Settings dummySettings{};
    const auto c = buildConstants(sourceWidth, sourceHeight, sourceWidth, sourceHeight,
                                  dummySettings, opts, false, false,
                                  addDeltaMode ? kNeuralFlagAddDeltaMode : 0u);
    impl_->bindAndDispatch(cmd, impl_->psoApplyView.Get(), c, base, base + 4,
                           static_cast<UINT>((sourceWidth + 7) / 8),
                           static_cast<UINT>((sourceHeight + 7) / 8));
    const auto uav = uavBarrier(hostOutputBuffer);
    cmd->ResourceBarrier(1, &uav);
}

void NeuralGpuPipeline::recordHashBuffer(ID3D12GraphicsCommandList* cmd,
                                         ID3D12Resource* hostInputBuffer,
                                         ID3D12Resource* hashUavBuffer, int sourceWidth,
                                         int sourceHeight) {
    const auto toCopy =
        barrier(hashUavBuffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->ResourceBarrier(1, &toCopy);
    cmd->CopyBufferRegion(hashUavBuffer, 0, impl_->zeroHashUpload.get(), 0, 32);
    const auto toUav =
        barrier(hashUavBuffer, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    cmd->ResourceBarrier(1, &toUav);

    const UINT pixels = static_cast<UINT>(sourceWidth) * static_cast<UINT>(sourceHeight);
    const UINT groups = (pixels + 255u) / 256u;
    if (groups > 65535u) {
        throw std::invalid_argument("recordHashBuffer exceeds D3D12 1D dispatch limit");
    }
    const UINT base = impl_->allocBlock(6);
    impl_->createBufSrv(base + 0, hostInputBuffer, 16, pixels);
    impl_->createBufSrv(base + 1, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createRawBufUav(base + 4, hashUavBuffer, 8);
    impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);

    const Feature18Settings dummySettings{};
    const NeuralPostOptions dummyOpts{};
    const auto c =
        buildConstants(sourceWidth, sourceHeight, sourceWidth, sourceHeight, dummySettings, dummyOpts);
    impl_->bindAndDispatch(cmd, impl_->psoHashReduce.Get(), c, base, base + 4, groups, 1);
    const auto uav = uavBarrier(hashUavBuffer);
    cmd->ResourceBarrier(1, &uav);
}

void NeuralGpuPipeline::recordPackProxyToLinearRgba8(ID3D12GraphicsCommandList* cmd,
                                                     ID3D12Resource* proxyTex,
                                                     ID3D12Resource* linearRgba8Out,
                                                     int targetWidth, int targetHeight) {
    const UINT pixels = static_cast<UINT>(targetWidth) * static_cast<UINT>(targetHeight);
    const UINT base = impl_->allocBlock(6);
    impl_->createTexSrv(base + 0, proxyTex, proxyTex->GetDesc().Format);
    impl_->createBufSrv(base + 1, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufUav(base + 4, linearRgba8Out, 4, pixels);
    impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);

    const Feature18Settings dummySettings{};
    const NeuralPostOptions dummyOpts{};
    const auto c =
        buildConstants(targetWidth, targetHeight, targetWidth, targetHeight, dummySettings, dummyOpts);
    impl_->bindAndDispatch(cmd, impl_->psoPackProxy.Get(), c, base, base + 4,
                           static_cast<UINT>((targetWidth + 7) / 8),
                           static_cast<UINT>((targetHeight + 7) / 8));
    const auto uav = uavBarrier(linearRgba8Out);
    cmd->ResourceBarrier(1, &uav);
}

void NeuralGpuPipeline::recordDensifyNvofToMotion(
    ID3D12GraphicsCommandList* cmd, ID3D12Resource* fwdSparseBuf, ID3D12Resource* bwdSparseBuf,
    ID3D12Resource* fwdCostBuf, ID3D12Resource* bwdCostBuf, ID3D12Resource* motionOutTex,
    ID3D12Resource* fullMotionOutBuf, int sourceWidth, int sourceHeight, int targetWidth,
    int targetHeight, int grid, bool bidirectional, bool hasCost) {
    const int safeGrid = std::max(grid, 1);
    const UINT sw = static_cast<UINT>((targetWidth + safeGrid - 1) / safeGrid);
    const UINT sh = static_cast<UINT>((targetHeight + safeGrid - 1) / safeGrid);
    const UINT sparseCount = sw * sh;
    const UINT costWords = (sparseCount + 3u) / 4u;
    const UINT fullPixels = static_cast<UINT>(sourceWidth) * static_cast<UINT>(sourceHeight);
    const bool wantFull = fullMotionOutBuf != nullptr;
    const bool sameSize = (sourceWidth == targetWidth && sourceHeight == targetHeight);

    auto dispatchPass = [&](bool fullOnly) {
        const UINT base = impl_->allocBlock(6);
        impl_->createBufSrv(base + 0, fwdSparseBuf ? fwdSparseBuf : impl_->dummySrvBuffer.get(), 4,
                            fwdSparseBuf ? sparseCount : 1);
        impl_->createBufSrv(base + 1,
                            bidirectional && bwdSparseBuf ? bwdSparseBuf : impl_->dummySrvBuffer.get(),
                            4, bidirectional && bwdSparseBuf ? sparseCount : 1);
        impl_->createBufSrv(base + 2, hasCost && fwdCostBuf ? fwdCostBuf : impl_->dummySrvBuffer.get(),
                            4, hasCost && fwdCostBuf ? costWords : 1);
        impl_->createBufSrv(
            base + 3,
            bidirectional && hasCost && bwdCostBuf ? bwdCostBuf : impl_->dummySrvBuffer.get(), 4,
            bidirectional && hasCost && bwdCostBuf ? costWords : 1);
        impl_->createTexUav(base + 4, motionOutTex, motionOutTex->GetDesc().Format);
        impl_->createBufUav(base + 5, wantFull ? fullMotionOutBuf : impl_->dummyUavBuffer.get(), 8,
                            wantFull ? fullPixels : 1);

        NeuralConstants c{};
        c.sourceWidth = static_cast<std::uint32_t>(sourceWidth);
        c.sourceHeight = static_cast<std::uint32_t>(sourceHeight);
        c.targetWidth = static_cast<std::uint32_t>(targetWidth);
        c.targetHeight = static_cast<std::uint32_t>(targetHeight);
        c.inputEncoding = static_cast<std::uint32_t>(safeGrid);
        c.premultiplied = sw;
        c.flipY = sh;
        std::uint32_t flags = 0;
        if (bidirectional && bwdSparseBuf) flags |= kNeuralFlagNvofBidir;
        if (hasCost && fwdCostBuf) flags |= kNeuralFlagNvofHasCost;
        if (wantFull) flags |= kNeuralFlagNvofWriteFull;
        if (fullOnly) flags |= kNeuralFlagNvofFullOnly;
        c.flags = flags;

        const int dw = fullOnly ? sourceWidth : targetWidth;
        const int dh = fullOnly ? sourceHeight : targetHeight;
        impl_->bindAndDispatch(cmd, impl_->psoDensifyNvof.Get(), c, base, base + 4,
                               static_cast<UINT>((dw + 7) / 8), static_cast<UINT>((dh + 7) / 8));
    };

    dispatchPass(false);
    if (wantFull && !sameSize) {
        dispatchPass(true);
    }
    if (wantFull) {
        D3D12_RESOURCE_BARRIER uavs[2]{uavBarrier(motionOutTex), uavBarrier(fullMotionOutBuf)};
        cmd->ResourceBarrier(2, uavs);
    } else {
        const auto uav = uavBarrier(motionOutTex);
        cmd->ResourceBarrier(1, &uav);
    }
}

void NeuralGpuPipeline::recordPrepareTemporalInput(
    ID3D12GraphicsCommandList* cmd, ID3D12Resource* hostOrigBuf, ID3D12Resource* hostCorrBuf,
    ID3D12Resource* currentDeltaOutBuf, ID3D12Resource* guideOutBuf, int sourceWidth,
    int sourceHeight, const Feature18Settings& settings, bool isFlowPlus) {
    const UINT pixels = static_cast<UINT>(sourceWidth) * static_cast<UINT>(sourceHeight);
    const UINT base = impl_->allocBlock(6);
    impl_->createBufSrv(base + 0, hostOrigBuf, 16, pixels);
    impl_->createBufSrv(base + 1, hostCorrBuf, 16, pixels);
    impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufUav(base + 4, currentDeltaOutBuf, 16, pixels);
    impl_->createBufUav(base + 5, guideOutBuf, 4, pixels);

    const NeuralPostOptions dummyOpts{};
    const auto c = buildConstants(sourceWidth, sourceHeight, sourceWidth, sourceHeight, settings,
                                  dummyOpts, false, false,
                                  isFlowPlus ? kNeuralFlagIsFlowPlus : 0u);
    impl_->bindAndDispatch(cmd, impl_->psoPrepareTemporal.Get(), c, base, base + 4,
                           static_cast<UINT>((sourceWidth + 7) / 8),
                           static_cast<UINT>((sourceHeight + 7) / 8));
    D3D12_RESOURCE_BARRIER uavs[2]{uavBarrier(currentDeltaOutBuf), uavBarrier(guideOutBuf)};
    cmd->ResourceBarrier(2, uavs);
}

void NeuralGpuPipeline::recordCopyMotionTexToBuffer(ID3D12GraphicsCommandList* cmd,
                                                    ID3D12Resource* motionTex,
                                                    ID3D12Resource* fullMotionOutBuf,
                                                    int flowWidth, int flowHeight, int sourceWidth,
                                                    int sourceHeight) {
    const UINT fullPixels = static_cast<UINT>(sourceWidth) * static_cast<UINT>(sourceHeight);
    const UINT base = impl_->allocBlock(6);
    impl_->createTexSrv(base + 0, motionTex, motionTex->GetDesc().Format);
    impl_->createBufSrv(base + 1, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 2, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufSrv(base + 3, impl_->dummySrvBuffer.get(), 16, 1);
    impl_->createBufUav(base + 4, fullMotionOutBuf, 8, fullPixels);
    impl_->createBufUav(base + 5, impl_->dummyUavBuffer.get(), 16, 1);

    const Feature18Settings dummySettings{};
    const NeuralPostOptions dummyOpts{};
    const auto c = buildConstants(sourceWidth, sourceHeight, flowWidth, flowHeight, dummySettings,
                                  dummyOpts);
    impl_->bindAndDispatch(cmd, impl_->psoCopyMotion.Get(), c, base, base + 4,
                           static_cast<UINT>((sourceWidth + 7) / 8),
                           static_cast<UINT>((sourceHeight + 7) / 8));
    const auto uav = uavBarrier(fullMotionOutBuf);
    cmd->ResourceBarrier(1, &uav);
}

void NeuralGpuPipeline::markSubmitted(ID3D12Fence* fence, std::uint64_t fenceValue) {
    impl_->dsIntermediate.submitted(fence, fenceValue);
    impl_->controlledResidual.submitted(fence, fenceValue);
    impl_->horizResidual.submitted(fence, fenceValue);
    impl_->dummySrvBuffer.submitted(fence, fenceValue);
    impl_->dummyUavBuffer.submitted(fence, fenceValue);
    impl_->dummyTex.submitted(fence, fenceValue);
    impl_->zeroHashUpload.submitted(fence, fenceValue);
}

void NeuralGpuPipeline::resetScratch() {
    impl_->dsIntermediate = {};
    impl_->controlledResidual = {};
    impl_->horizResidual = {};
    impl_->dsSW = impl_->dsTH = 0;
    impl_->resSW = impl_->resSH = impl_->resTW = impl_->resTH = 0;
}

}  // namespace resolve_dlss5
