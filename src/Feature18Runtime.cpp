// SPDX-License-Identifier: GPL-3.0-only

#include "Feature18Runtime.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <nvsdk_ngx.h>
#include <winver.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

#include "ColorPipeline.h"
#include "FastHash.h"
#include "GpuResourcePool.h"
#include "LaminarFlow.h"
#include "NeuralGpuPipeline.h"
#include "ParallelRows.h"

namespace resolve_dlss5 {
namespace {

using Microsoft::WRL::ComPtr;

constexpr NVSDK_NGX_Feature kFeatureDlssNr = static_cast<NVSDK_NGX_Feature>(18);
constexpr unsigned long long kSignedSnippetApplicationId = 0x0876232Cull;
constexpr char kProjectId[] = "7c134ab9-9677-4af5-a2b2-bca943350861";
constexpr char kEngineVersion[] = "Resolve-DLSS5-0.6";
constexpr DWORD kFenceTimeoutMs = 10000;

using SnippetInitExtFn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*,
                                                       ID3D12Device*, NVSDK_NGX_Version,
                                                       const NVSDK_NGX_Parameter*);
using CreateFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature,
                                                      NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using EvaluateFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*,
                                                        const NVSDK_NGX_Handle*,
                                                        const NVSDK_NGX_Parameter*,
                                                        PFN_NVSDK_NGX_ProgressCallback);
using ReleaseFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
using ShutdownFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);
using GetModuleFileNameWFn = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);

std::atomic<HMODULE> g_callerModule = nullptr;
std::atomic<GetModuleFileNameWFn> g_originalGetModuleFileNameW = nullptr;
std::mutex g_logMutex;
std::mutex g_hookMutex;
std::mutex g_runtimeExecutionMutex;
HMODULE g_hookedSnippetModule = nullptr;
void** g_hookedIatSlot = nullptr;
std::uint32_t g_hookReferenceCount = 0;

template <typename T>
void* functionAddress(T function) noexcept {
    void* result = nullptr;
    static_assert(sizeof(function) == sizeof(result));
    std::memcpy(&result, &function, sizeof(result));
    return result;
}

template <typename T>
T getExport(HMODULE module, const char* name) noexcept {
    return reinterpret_cast<T>(GetProcAddress(module, name));
}

bool ngxSucceeded(NVSDK_NGX_Result result) noexcept { return NVSDK_NGX_SUCCEED(result); }

LONG captureNgxException(DWORD code, DWORD* sehCode) noexcept {
    *sehCode = code;
    return EXCEPTION_EXECUTE_HANDLER;
}

void NVSDK_CONV ngxResourceReleaseCallback(IUnknown* resource) noexcept {
    if (resource) {
        resource->Release();
    }
}

NVSDK_NGX_Result callCoreInitSafely(const wchar_t* applicationDataPath, ID3D12Device* device,
                                    const NVSDK_NGX_FeatureCommonInfo* featureInfo,
                                    DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return NVSDK_NGX_D3D12_Init_with_ProjectID(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                   kEngineVersion, applicationDataPath, device,
                                                   featureInfo, NVSDK_NGX_Version_API);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callAllocateParametersSafely(NVSDK_NGX_Parameter** parameters,
                                              DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return NVSDK_NGX_D3D12_AllocateParameters(parameters);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callCreateFeatureSafely(CreateFeatureFn function,
                                         ID3D12GraphicsCommandList* commandList,
                                         NVSDK_NGX_Parameter* parameters,
                                         NVSDK_NGX_Handle** feature, DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(commandList, kFeatureDlssNr, parameters, feature);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callEvaluateFeatureSafely(EvaluateFeatureFn function,
                                           ID3D12GraphicsCommandList* commandList,
                                           const NVSDK_NGX_Handle* feature,
                                           const NVSDK_NGX_Parameter* parameters,
                                           DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(commandList, feature, parameters, nullptr);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callReleaseFeatureSafely(ReleaseFeatureFn function, NVSDK_NGX_Handle* feature,
                                          DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(feature);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callDestroyParametersSafely(NVSDK_NGX_Parameter* parameters,
                                             DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return NVSDK_NGX_D3D12_DestroyParameters(parameters);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callShutdownSafely(ShutdownFn function, ID3D12Device* device,
                                    DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(device);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result callSnippetInitSafely(SnippetInitExtFn function,
                                       const wchar_t* applicationDataPath, ID3D12Device* device,
                                       DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        return function(kSignedSnippetApplicationId, applicationDataPath, device,
                        NVSDK_NGX_Version_API, nullptr);
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

NVSDK_NGX_Result NVSDK_CONV setScalingRatioCallback(NVSDK_NGX_Parameter* parameters) noexcept {
    __try {
        if (!parameters) {
            return NVSDK_NGX_Result_FAIL_InvalidParameter;
        }
        parameters->Set(ngx_parameter::ScalingRatio, 1.0F);
        return NVSDK_NGX_Result_Success;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return NVSDK_NGX_Result_FAIL_PlatformError;
    }
}

bool setCreateParametersSafely(NVSDK_NGX_Parameter* parameters, unsigned int width,
                               unsigned int height, int modelPreset, DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        parameters->Set(ngx_parameter::Width, width);
        parameters->Set(ngx_parameter::Height, height);
        parameters->Set(ngx_parameter::InputWidth, width);
        parameters->Set(ngx_parameter::InputHeight, height);
        parameters->Set(ngx_parameter::OutputWidth, width);
        parameters->Set(ngx_parameter::OutputHeight, height);
        parameters->Set(ngx_parameter::OutputDotWidth, width);
        parameters->Set(ngx_parameter::OutputDotHeight, height);
        parameters->Set(ngx_parameter::Upscaling, 0U);
        parameters->Set(ngx_parameter::Scale, 1.0F);
        parameters->Set(ngx_parameter::ScalingRatio, 1.0F);
        parameters->Set(ngx_parameter::ScalingRatioCallback,
                        functionAddress(&setScalingRatioCallback));
        parameters->Set(ngx_parameter::Preset, static_cast<unsigned int>(std::clamp(modelPreset, 0, 2)));
        parameters->Set(NVSDK_NGX_Parameter_Width, width);
        parameters->Set(NVSDK_NGX_Parameter_Height, height);
        parameters->Set(NVSDK_NGX_Parameter_PerfQualityValue,
                        static_cast<int>(NVSDK_NGX_PerfQuality_Value_Balanced));
        parameters->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1U);
        parameters->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1U);
        parameters->Set(NVSDK_NGX_Parameter_ResourceReleaseCallback,
                        functionAddress(&ngxResourceReleaseCallback));
        return true;
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return false;
    }
}

void setFullSubrect(NVSDK_NGX_Parameter* parameters, const char* baseX, const char* baseY,
                    const char* widthName, const char* heightName, unsigned int width,
                    unsigned int height) {
    parameters->Set(baseX, 0U);
    parameters->Set(baseY, 0U);
    parameters->Set(widthName, width);
    parameters->Set(heightName, height);
}

bool setEvaluateParametersSafely(NVSDK_NGX_Parameter* parameters, ID3D12Resource* color,
                                 ID3D12Resource* output, ID3D12Resource* motion,
                                 ID3D12Resource* depth, unsigned int width, unsigned int height,
                                 const Feature18Settings* settings, bool resetHistory,
                                 DWORD* sehCode) noexcept {
    *sehCode = 0;
    __try {
        parameters->Set(ngx_parameter::Color, color);
        parameters->Set(ngx_parameter::Output, output);
        parameters->Set(ngx_parameter::MotionVectors, motion);
        parameters->Set(ngx_parameter::Depth, depth);
        setFullSubrect(parameters, ngx_parameter::ColorSubrectBaseX,
                       ngx_parameter::ColorSubrectBaseY, ngx_parameter::ColorSubrectWidth,
                       ngx_parameter::ColorSubrectHeight, width, height);
        setFullSubrect(parameters, ngx_parameter::OutputSubrectBaseX,
                       ngx_parameter::OutputSubrectBaseY, ngx_parameter::OutputSubrectWidth,
                       ngx_parameter::OutputSubrectHeight, width, height);
        setFullSubrect(parameters, ngx_parameter::MotionSubrectBaseX,
                       ngx_parameter::MotionSubrectBaseY, ngx_parameter::MotionSubrectWidth,
                       ngx_parameter::MotionSubrectHeight, width, height);
        setFullSubrect(parameters, ngx_parameter::DepthSubrectBaseX,
                       ngx_parameter::DepthSubrectBaseY, ngx_parameter::DepthSubrectWidth,
                       ngx_parameter::DepthSubrectHeight, width, height);
        parameters->Set(ngx_parameter::MotionScaleX, settings->motionScaleX);
        parameters->Set(ngx_parameter::MotionScaleY, settings->motionScaleY);
        const int depthInverted = settings->depthConvention == DepthConvention::ForceNormal ? 0 : 1;
        parameters->Set(ngx_parameter::DepthInverted, depthInverted);
        parameters->Set(ngx_parameter::IndicatorInvertX, 0);
        parameters->Set(ngx_parameter::IndicatorInvertY, 0);
        parameters->Set(ngx_parameter::Enabled, 1);
        parameters->Set(ngx_parameter::Reset, resetHistory ? 1 : 0);
        parameters->Set(ngx_parameter::Style, settings->style);
        parameters->Set(ngx_parameter::Intensity, settings->intensity);
        parameters->Set(ngx_parameter::LocalToneStrength, settings->localToneStrength);
        parameters->Set(ngx_parameter::LocalStructureStrength, settings->localStructureStrength);
        parameters->Set(ngx_parameter::SkinStructureStrength, settings->skinStructureStrength);
        parameters->Set(ngx_parameter::UseAutoMask, settings->useAutoMask ? 1 : 0);
        parameters->Set(ngx_parameter::UiCorrection, settings->uiCorrection ? 1 : 0);
        return true;
    } __except (captureNgxException(GetExceptionCode(), sehCode)) {
        return false;
    }
}

DWORD WINAPI snippetGetModuleFileNameW(HMODULE module, LPWSTR filename, DWORD size) noexcept {
    if (module == g_callerModule.load(std::memory_order_acquire)) {
        constexpr wchar_t kAuthorizedCaller[] = L"nvngx.dll";
        constexpr DWORD kAuthorizedLength = ARRAYSIZE(kAuthorizedCaller) - 1;
        if (!filename || !size) {
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return 0;
        }
        if (size <= kAuthorizedLength) {
            if (size > 1) {
                std::memcpy(filename, kAuthorizedCaller,
                            static_cast<std::size_t>(size - 1) * sizeof(wchar_t));
            }
            filename[size - 1] = L'\0';
            SetLastError(ERROR_INSUFFICIENT_BUFFER);
            return size;
        }
        std::memcpy(filename, kAuthorizedCaller, sizeof(kAuthorizedCaller));
        return kAuthorizedLength;
    }

    const auto original = g_originalGetModuleFileNameW.load(std::memory_order_acquire);
    if (original) {
        return original(module, filename, size);
    }
    SetLastError(ERROR_INVALID_FUNCTION);
    return 0;
}

void** findImportedFunctionSlot(HMODULE module, const char* functionName) noexcept {
    if (!module || !functionName) {
        return nullptr;
    }
    auto* base = reinterpret_cast<std::byte*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return nullptr;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return nullptr;
    }
    const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress || !directory.Size ||
        directory.VirtualAddress >= nt->OptionalHeader.SizeOfImage ||
        directory.Size > nt->OptionalHeader.SizeOfImage ||
        directory.VirtualAddress > nt->OptionalHeader.SizeOfImage - directory.Size) {
        return nullptr;
    }
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
    const auto* descriptorEnd = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(
        base + directory.VirtualAddress + directory.Size);
    for (; descriptor < descriptorEnd && descriptor->Name; ++descriptor) {
        if (descriptor->Name >= nt->OptionalHeader.SizeOfImage) {
            continue;
        }
        const char* libraryName = reinterpret_cast<const char*>(base + descriptor->Name);
        if (_stricmp(libraryName, "KERNEL32.dll") != 0 &&
            _stricmp(libraryName, "api-ms-win-core-libraryloader-l1-2-0.dll") != 0 &&
            _stricmp(libraryName, "api-ms-win-core-libraryloader-l1-1-0.dll") != 0) {
            continue;
        }
        if (!descriptor->OriginalFirstThunk || !descriptor->FirstThunk) {
            continue;
        }
        auto* nameThunk =
            reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->OriginalFirstThunk);
        auto* addressThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + descriptor->FirstThunk);
        for (; nameThunk->u1.AddressOfData; ++nameThunk, ++addressThunk) {
            if (IMAGE_SNAP_BY_ORDINAL64(nameThunk->u1.Ordinal)) {
                continue;
            }
            const auto nameRva = static_cast<std::uint32_t>(nameThunk->u1.AddressOfData);
            if (nameRva >= nt->OptionalHeader.SizeOfImage) {
                return nullptr;
            }
            const auto* import = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + nameRva);
            if (std::strcmp(reinterpret_cast<const char*>(import->Name), functionName) == 0) {
                return reinterpret_cast<void**>(&addressThunk->u1.Function);
            }
        }
    }
    return nullptr;
}

bool installSnippetCallerCompatibility(HMODULE snippetModule, void*** slotOut) noexcept {
    std::scoped_lock lock(g_hookMutex);
    void** slot = findImportedFunctionSlot(snippetModule, "GetModuleFileNameW");
    if (!slot) {
        return false;
    }
    if (g_hookReferenceCount != 0) {
        if (snippetModule != g_hookedSnippetModule || slot != g_hookedIatSlot) {
            return false;
        }
        ++g_hookReferenceCount;
        *slotOut = slot;
        writeDiagnosticLog("Reused process-level DLSSNR caller hook: refs=" +
                           std::to_string(g_hookReferenceCount));
        return true;
    }
    const void* hookAddress = functionAddress(&snippetGetModuleFileNameW);
    HMODULE callerModule = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(hookAddress), &callerModule)) {
        return false;
    }
    DWORD oldProtection = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtection)) {
        return false;
    }
    g_callerModule.store(callerModule, std::memory_order_release);
    void* original = InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot),
                                                const_cast<void*>(hookAddress));
    GetModuleFileNameWFn originalFunction = nullptr;
    std::memcpy(&originalFunction, &original, sizeof(original));
    g_originalGetModuleFileNameW.store(originalFunction, std::memory_order_release);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), oldProtection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    if (!originalFunction) {
        return false;
    }
    g_hookedSnippetModule = snippetModule;
    g_hookedIatSlot = slot;
    g_hookReferenceCount = 1;
    *slotOut = slot;
    writeDiagnosticLog("Installed process-level DLSSNR caller hook: refs=1");
    return true;
}

bool restoreSnippetCallerCompatibility(void** slot) noexcept {
    if (!slot) {
        return true;
    }
    std::scoped_lock lock(g_hookMutex);
    if (g_hookReferenceCount == 0 || slot != g_hookedIatSlot) {
        return false;
    }
    if (g_hookReferenceCount > 1) {
        --g_hookReferenceCount;
        writeDiagnosticLog("Released shared DLSSNR caller hook reference: refs=" +
                           std::to_string(g_hookReferenceCount));
        return true;
    }
    const auto original = g_originalGetModuleFileNameW.load(std::memory_order_acquire);
    DWORD oldProtection = 0;
    if (!original || !VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProtection)) {
        return false;
    }
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), functionAddress(original));
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), oldProtection, &ignored);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    g_originalGetModuleFileNameW.store(nullptr, std::memory_order_release);
    g_callerModule.store(nullptr, std::memory_order_release);
    g_hookedSnippetModule = nullptr;
    g_hookedIatSlot = nullptr;
    g_hookReferenceCount = 0;
    writeDiagnosticLog("Restored process-level DLSSNR caller hook: refs=0");
    return true;
}

std::filesystem::path moduleDirectory() {
    HMODULE module = nullptr;
    const void* address = functionAddress(&moduleDirectory);
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address), &module)) {
        return {};
    }
    std::wstring path(32768, L'\0');
    const DWORD size = GetModuleFileNameW(module, path.data(), static_cast<DWORD>(path.size()));
    if (!size || size >= path.size()) {
        return {};
    }
    path.resize(size);
    return std::filesystem::path(path).parent_path();
}

std::filesystem::path resolveSnippetDllPath() {
    std::wstring overridePath(32768, L'\0');
    const DWORD size = GetEnvironmentVariableW(L"RESOLVE_DLSS5_RUNTIME_DLL", overridePath.data(),
                                               static_cast<DWORD>(overridePath.size()));
    if (size > 0 && size < overridePath.size()) {
        overridePath.resize(size);
        std::filesystem::path p(overridePath);
        if (std::filesystem::exists(p)) {
            return p;
        }
    }
    return moduleDirectory() / L"runtime" / L"nvngx_dlssnr.dll";
}

std::filesystem::path applicationDataDirectory() {
    std::wstring root(32768, L'\0');
    const DWORD size =
        GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), static_cast<DWORD>(root.size()));
    if (!size || size >= root.size()) {
        return moduleDirectory();
    }
    root.resize(size);
    return std::filesystem::path(root) / L"ResolveDlss5" / L"NGX";
}

D3D12_RESOURCE_DESC textureDescription(int width, int height, DXGI_FORMAT format,
                                       D3D12_RESOURCE_FLAGS flags) noexcept {
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = static_cast<UINT64>(width);
    description.Height = static_cast<UINT>(height);
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags = flags;
    return description;
}

D3D12_RESOURCE_DESC bufferDescription(UINT64 size, bool uav = false) noexcept {
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = size;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    description.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return description;
}

D3D12_RESOURCE_BARRIER transitionBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
                                         D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

struct PassSignature {
    int style = 0;
    float intensity = 1.0f;
    float localToneStrength = 1.0f;
    float localStructureStrength = 1.0f;
    float skinStructureStrength = 0.0f;
    bool useAutoMask = false;
    bool uiCorrection = false;
    bool operator==(const PassSignature&) const = default;
};

PassSignature extractPassSignature(const Feature18Settings& s, int passIndex) noexcept {
    if (passIndex == 0) {
        return {s.style,
                s.intensity,
                s.localToneStrength,
                s.localStructureStrength,
                s.skinStructureStrength,
                s.useAutoMask,
                s.uiCorrection};
    }
    const auto& p = s.additionalPasses[static_cast<std::size_t>(passIndex - 1)];
    return {p.style,
            p.intensity,
            p.localToneStrength,
            p.localStructureStrength,
            p.skinStructureStrength,
            p.useAutoMask,
            p.uiCorrection};
}

struct EncodingKey {
    InputEncoding encoding = InputEncoding::Automatic;
    float paperWhiteScale = 1.0f;
    float referenceWhiteNits = 203.0f;
    float peakNits = 1000.0f;
    bool premultiplied = false;
    bool operator==(const EncodingKey&) const = default;
};

EncodingKey extractEncodingKey(const Feature18Settings& s) noexcept {
    return {s.inputEncoding, s.paperWhiteScale, s.referenceWhiteNits, s.peakNits, s.premultiplied};
}

struct SharedDeviceSession {
    ComPtr<ID3D12Device> device;
    LUID adapterLuid{};
    std::shared_ptr<GpuResourcePool> pool;
    std::unique_ptr<NeuralGpuPipeline> gpuPipeline;
    std::unique_ptr<LaminarFlow> laminarFlow;
    const void* lastLaminarOwner = nullptr;
    int lastLaminarW = 0;
    int lastLaminarH = 0;
    const void* lastGpuOwner = nullptr;
    ComPtr<ID3D12Fence> lastGpuFence;
    std::uint64_t lastGpuFenceValue = 0;
    bool coreInitialized = false, snippetInitialized = false;
    HMODULE module = nullptr;
    void** hook = nullptr;
    std::string snippetVersion;
    SnippetInitExtFn init = nullptr;
    CreateFeatureFn create = nullptr;
    EvaluateFeatureFn evaluate = nullptr;
    ReleaseFeatureFn release = nullptr;
    ShutdownFn shutdown = nullptr;

    LaminarFlow& ensureLaminarFlow() {
        if (!laminarFlow) {
            laminarFlow = std::make_unique<LaminarFlow>();
            laminarFlow->setSharedDevice(device.Get(), adapterLuid);
        }
        return *laminarFlow;
    }

    ~SharedDeviceSession() {
        // Release GPU pipeline/Laminar/pool refs before NGX shutdown.
        lastGpuFence.Reset();
        lastGpuOwner = nullptr;
        lastLaminarOwner = nullptr;
        laminarFlow.reset();
        gpuPipeline.reset();
        pool.reset();
        // Only shut down this session's own ID3D12Device* (never pass nullptr to
        // NVSDK_NGX_D3D12_Shutdown1, which would tear down all live sessions), and use
        // the ref-counted IAT hook so an old dead session never unhooks a newer live session.
        DWORD seh = 0;
        if (snippetInitialized && shutdown && device)
            callShutdownSafely(shutdown, device.Get(), &seh);
        const bool restored = restoreSnippetCallerCompatibility(hook);
        if (module && restored) FreeLibrary(module);
        if (coreInitialized && device)
            callShutdownSafely(static_cast<ShutdownFn>(&NVSDK_NGX_D3D12_Shutdown1), device.Get(),
                               &seh);
        writeDiagnosticLog("Last shared device/session consumer released");
    }
};
std::weak_ptr<SharedDeviceSession> g_deviceSession;

bool belongsToDevice(ID3D12DeviceChild* child, ID3D12Device* expected) noexcept {
    if (!child || !expected) return true;
    ComPtr<ID3D12Device> owner;
    if (FAILED(child->GetDevice(IID_PPV_ARGS(&owner)))) return false;
    return owner.Get() == expected;
}

struct OpenCommandListGuard {
    ID3D12GraphicsCommandList* list = nullptr;
    bool open = false;
    void arm(ID3D12GraphicsCommandList* l) noexcept {
        list = l;
        open = (l != nullptr);
    }
    void disarm() noexcept { open = false; }
    void closeIfOpen() noexcept {
        if (open && list) {
            list->Close();
            open = false;
        }
    }
    ~OpenCommandListGuard() { closeIfOpen(); }
};

}  // namespace

std::string queryFileVersionString(const std::wstring& path) noexcept {
    try {
        DWORD handle = 0;
        const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
        if (!size) return "unknown";
        std::vector<std::byte> data(size);
        if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return "unknown";
        VS_FIXEDFILEINFO* info = nullptr;
        UINT infoLen = 0;
        if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &infoLen) ||
            !info || infoLen < sizeof(VS_FIXEDFILEINFO)) {
            return "unknown";
        }
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                      static_cast<unsigned>(HIWORD(info->dwFileVersionMS)),
                      static_cast<unsigned>(LOWORD(info->dwFileVersionMS)),
                      static_cast<unsigned>(HIWORD(info->dwFileVersionLS)),
                      static_cast<unsigned>(LOWORD(info->dwFileVersionLS)));
        return std::string(buf);
    } catch (...) {
        return "unknown";
    }
}

struct Feature18Runtime::Impl {
    mutable std::mutex mutex;
    mutable std::mutex snapshotMutex;  // Leaf lock for UI-safe read-only status/accessors
    std::string lastError;
    int width = 0;
    int height = 0;
    int targetWidth = 0;
    int targetHeight = 0;
    ModelPreset modelPreset = ModelPreset::Automatic;
    int passCount = 1;
    struct Pass {
        NVSDK_NGX_Parameter* parameters = nullptr;
        NVSDK_NGX_Handle* feature = nullptr;
        ComPtr<ID3D12Resource> output;
    };
    std::array<Pass, 2> passes;
    bool initialized = false;
    bool failureLatched = false;
    bool needsNgxReset = true;
    std::atomic<bool> deviceRemoved{false};

    // Cached snapshot guarded strictly by snapshotMutex (never waits on GPU execution)
    std::string snapLastError;
    std::string snapSnippetVersion;
    bool snapInitialized = false;
    bool snapFailureLatched = false;
    ComPtr<ID3D12Device> snapDevice;
    ID3D12CommandQueue* snapQueue = nullptr;
    LUID snapAdapterLuid{};
    std::shared_ptr<GpuResourcePool> snapPool;

    std::shared_ptr<SharedDeviceSession> session;
    std::vector<GpuResourcePool::Lease> leases;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commandList;
    ComPtr<ID3D12CommandAllocator> allocatorPhaseA;
    ComPtr<ID3D12GraphicsCommandList> commandListPhaseA;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    std::uint64_t fenceValue = 0;
    std::uint64_t evaluateCount = 0;

    // GPU textures & buffers
    ComPtr<ID3D12Resource> proxyFull;      // SourceExtent R8G8B8A8_UNORM
    ComPtr<ID3D12Resource> input;          // TargetExtent R8G8B8A8_UNORM (or aliases proxyFull)
    ComPtr<ID3D12Resource> output;         // TargetExtent R8G8B8A8_UNORM (Pass 1)
    ComPtr<ID3D12Resource> motion;         // TargetExtent R16G16_FLOAT (UAV)
    ComPtr<ID3D12Resource> depth;          // TargetExtent R32_FLOAT

    ComPtr<ID3D12Resource> hostInputUpload;    // SourceExtent float4 UPLOAD (CPU path)
    ComPtr<ID3D12Resource> hostOutputDefault;  // SourceExtent float4 DEFAULT UAV (CPU / temporal scratch)
    ComPtr<ID3D12Resource> hostOutputReadback; // SourceExtent float4 READBACK (CPU path)
    ComPtr<ID3D12Resource> motionBufUpload;    // SourceExtent float2 UPLOAD
    ComPtr<ID3D12Resource> confBufUpload;      // SourceExtent float UPLOAD
    ComPtr<ID3D12Resource> proxyReadback;      // TargetExtent R8G8B8A8_UNORM READBACK (returnNeuralProxy)
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT proxyReadbackFootprint{};

    // Lazy GPU-native temporal scratch buffers (allocated only when GPU Anti-flicker is active)
    ComPtr<ID3D12Resource> tempCurrentBuf;     // SourceExtent float4 DEFAULT UAV
    ComPtr<ID3D12Resource> tempGuideBuf;       // SourceExtent uint DEFAULT UAV
    ComPtr<ID3D12Resource> tempDeltaOutBuf;    // SourceExtent float4 DEFAULT UAV
    ComPtr<ID3D12Resource> gpuFullMotionBuf;   // SourceExtent float2 DEFAULT UAV
    bool gpuFullMotionValid = false;
    bool tempDeltaOutValid = false;

    float* mappedHostInput = nullptr;
    float* mappedMotionBuf = nullptr;
    float* mappedConfBuf = nullptr;

    // Pass-suffix cache metadata (GPU textures remain resident in output & passes[i].output)
    bool cacheValid = false;
    std::array<unsigned char, 32> cachedSourceDigest{};
    std::array<unsigned char, 32> cachedMotionDigest{};
    bool cachedHasMotion = false;
    EncodingKey cachedEncoding{};
    int cachedPassCount = 0;
    std::array<PassSignature, 3> cachedPasses{};

    // GPU-shared pass-suffix cache metadata (for zero-copy CUDA-D3D12 path)
    bool gpuCacheValid = false;
    GpuFrameCacheKey gpuCacheKey{};
    EncodingKey gpuCachedEncoding{};
    int gpuCachedPassCount = 0;
    std::array<PassSignature, 3> gpuCachedPasses{};

    NVSDK_NGX_Parameter* parameters = nullptr;
    NVSDK_NGX_Handle* feature = nullptr;
    HMODULE snippetModule = nullptr;
    SnippetInitExtFn snippetInit = nullptr;
    CreateFeatureFn snippetCreate = nullptr;
    EvaluateFeatureFn snippetEvaluate = nullptr;
    ReleaseFeatureFn snippetRelease = nullptr;
    ShutdownFn snippetShutdown = nullptr;
    void** snippetIatSlot = nullptr;

    void invalidatePassCache() noexcept {
        cacheValid = false;
        cachedPassCount = 0;
        gpuCacheValid = false;
        gpuCachedPassCount = 0;
        gpuFullMotionValid = false;
        tempDeltaOutValid = false;
    }

    bool ensureHostOutputDefault() {
        if (hostOutputDefault) return true;
        const UINT64 hostBytes = static_cast<UINT64>(width) * height * 16ULL;
        return createBuffer(hostBytes, D3D12_HEAP_TYPE_DEFAULT,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, hostOutputDefault, true);
    }

    bool ensureCpuTransferBuffers(bool needProxyReadback) {
        const UINT64 hostBytes = static_cast<UINT64>(width) * height * 16ULL;
        const D3D12_RANGE noRead{0, 0};
        if (!hostInputUpload) {
            if (!createBuffer(hostBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                              hostInputUpload)) {
                return false;
            }
            void* mapped = nullptr;
            const HRESULT hr = hostInputUpload->Map(0, &noRead, &mapped);
            if (FAILED(hr) || !mapped) {
                return failHrOrDeviceRemoved("Map hostInputUpload", hr);
            }
            mappedHostInput = static_cast<float*>(mapped);
        }
        if (!needProxyReadback) {
            if (!ensureHostOutputDefault()) return false;
            if (!hostOutputReadback &&
                !createBuffer(hostBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                              hostOutputReadback)) {
                return false;
            }
        } else if (!proxyReadback) {
            const auto outDesc = output->GetDesc();
            UINT64 total = 0;
            device->GetCopyableFootprints(&outDesc, 0, 1, 0, &proxyReadbackFootprint, nullptr,
                                          nullptr, &total);
            if (!createBuffer(total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                              proxyReadback)) {
                return false;
            }
        }
        return true;
    }

    bool ensureMotionUploadBuffers(bool needConfidence) {
        const UINT64 motionBytes = static_cast<UINT64>(width) * height * 8ULL;
        const UINT64 confBytes = static_cast<UINT64>(width) * height * 4ULL;
        const D3D12_RANGE noRead{0, 0};
        if (!motionBufUpload) {
            if (!createBuffer(motionBytes, D3D12_HEAP_TYPE_UPLOAD,
                              D3D12_RESOURCE_STATE_GENERIC_READ, motionBufUpload)) {
                return false;
            }
            void* mapped = nullptr;
            const HRESULT hr = motionBufUpload->Map(0, &noRead, &mapped);
            if (FAILED(hr) || !mapped) {
                return failHrOrDeviceRemoved("Map motionBufUpload", hr);
            }
            mappedMotionBuf = static_cast<float*>(mapped);
        }
        if (needConfidence && !confBufUpload) {
            if (!createBuffer(confBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                              confBufUpload)) {
                return false;
            }
            void* mapped = nullptr;
            const HRESULT hr = confBufUpload->Map(0, &noRead, &mapped);
            if (FAILED(hr) || !mapped) {
                return failHrOrDeviceRemoved("Map confBufUpload", hr);
            }
            mappedConfBuf = static_cast<float*>(mapped);
        }
        return true;
    }

    bool ensureGpuTemporalScratch() {
        if (!ensureHostOutputDefault()) return false;
        const UINT64 pixels = static_cast<UINT64>(width) * height;
        if (!tempCurrentBuf &&
            !createBuffer(pixels * 16ULL, D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, tempCurrentBuf, true)) {
            return false;
        }
        if (!tempGuideBuf &&
            !createBuffer(pixels * 4ULL, D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, tempGuideBuf, true)) {
            return false;
        }
        if (!tempDeltaOutBuf &&
            !createBuffer(pixels * 16ULL, D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, tempDeltaOutBuf, true)) {
            return false;
        }
        if (!gpuFullMotionBuf &&
            !createBuffer(pixels * 8ULL, D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, gpuFullMotionBuf, true)) {
            return false;
        }
        return true;
    }

    void syncSnapshot() noexcept {
        try {
            std::scoped_lock slock(snapshotMutex);
            snapLastError = lastError;
            snapInitialized = initialized;
            snapFailureLatched = failureLatched;
            snapDevice = device;
            snapQueue = queue.Get();
            snapAdapterLuid = session ? session->adapterLuid : LUID{};
            snapPool = session ? session->pool : nullptr;
            if (session && !session->snippetVersion.empty()) {
                snapSnippetVersion = session->snippetVersion;
            }
        } catch (...) {
        }
    }

    NeuralGpuPipeline* sharedPipeline() const noexcept {
        return session ? session->gpuPipeline.get() : nullptr;
    }

    bool waitForSharedPipelineOrder() {
        if (!session || !queue) return true;
        if (session->lastGpuOwner != nullptr && session->lastGpuOwner != this &&
            session->lastGpuFence && session->lastGpuFenceValue > 0) {
            const std::uint64_t done = session->lastGpuFence->GetCompletedValue();
            if (done != std::numeric_limits<std::uint64_t>::max() &&
                done < session->lastGpuFenceValue) {
                const HRESULT hr =
                    queue->Wait(session->lastGpuFence.Get(), session->lastGpuFenceValue);
                if (FAILED(hr)) {
                    return failHrOrDeviceRemoved("Queue wait on shared pipeline fence", hr);
                }
            }
        }
        return true;
    }

    void waitSharedFenceBoundedCpu() noexcept {
        if (!session || !session->lastGpuFence || session->lastGpuFenceValue == 0) return;
        const std::uint64_t done = session->lastGpuFence->GetCompletedValue();
        if (done == std::numeric_limits<std::uint64_t>::max() ||
            done >= session->lastGpuFenceValue) {
            return;
        }
        if (fenceEvent) {
            ResetEvent(fenceEvent);
            if (SUCCEEDED(session->lastGpuFence->SetEventOnCompletion(session->lastGpuFenceValue,
                                                                      fenceEvent))) {
                WaitForSingleObject(fenceEvent, kFenceTimeoutMs);
            }
        }
    }

    void markSharedPipelineSubmitted(std::uint64_t internalFenceVal) noexcept {
        for (auto& lease : leases) lease.submitted(fence.Get(), internalFenceVal);
        if (auto* pipe = sharedPipeline()) {
            pipe->markSubmitted(fence.Get(), internalFenceVal);
        }
        if (session) {
            session->lastGpuOwner = this;
            session->lastGpuFence = fence;
            session->lastGpuFenceValue = internalFenceVal;
        }
    }

    bool fail(const std::string& message) {
        lastError = message;
        syncSnapshot();
        writeDiagnosticLog("ERROR: " + message);
        return false;
    }

    bool failHr(const char* operation, HRESULT result) {
        char message[192]{};
        std::snprintf(message, sizeof(message), "%s failed (HRESULT 0x%08X)", operation,
                      static_cast<unsigned int>(result));
        return fail(message);
    }

    bool markDeviceRemoved(const char* operation, HRESULT reason) {
        invalidatePassCache();
        deviceRemoved.store(true, std::memory_order_release);
        if (auto current = g_deviceSession.lock();
            !current || current == session ||
            (current->device && FAILED(current->device->GetDeviceRemovedReason()))) {
            g_deviceSession.reset();
        }
        char message[256]{};
        std::snprintf(message, sizeof(message),
                      "%s: D3D12 device removed (GetDeviceRemovedReason=0x%08X)", operation,
                      static_cast<unsigned int>(reason));
        return fail(message);
    }

    bool failHrOrDeviceRemoved(const char* operation, HRESULT result) {
        if (device) {
            const HRESULT removedReason = device->GetDeviceRemovedReason();
            if (FAILED(removedReason)) {
                return markDeviceRemoved(operation, removedReason);
            }
        }
        if (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET ||
            result == DXGI_ERROR_DEVICE_HUNG || result == DXGI_ERROR_DRIVER_INTERNAL_ERROR) {
            return markDeviceRemoved(operation, result);
        }
        return failHr(operation, result);
    }

    bool failNgx(const char* operation, NVSDK_NGX_Result result, DWORD sehCode) {
        char message[224]{};
        if (sehCode) {
            std::snprintf(message, sizeof(message), "%s raised SEH 0x%08X", operation,
                          static_cast<unsigned int>(sehCode));
        } else {
            std::snprintf(message, sizeof(message), "%s failed (NGX 0x%08X)", operation,
                          static_cast<unsigned int>(result));
        }
        return fail(message);
    }

    bool waitForFenceValue(std::uint64_t value) {
        if (!fence || value == 0) return true;
        const std::uint64_t completed = fence->GetCompletedValue();
        if (completed == std::numeric_limits<std::uint64_t>::max()) {
            const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
            return markDeviceRemoved("D3D12 fence returned UINT64_MAX",
                                     FAILED(reason) ? reason : DXGI_ERROR_DEVICE_REMOVED);
        }
        if (device) {
            const HRESULT reason = device->GetDeviceRemovedReason();
            if (FAILED(reason)) {
                return markDeviceRemoved("waitForFenceValue post-signal check", reason);
            }
        }
        if (completed >= value) {
            return true;
        }
        ResetEvent(fenceEvent);
        const HRESULT result = fence->SetEventOnCompletion(value, fenceEvent);
        if (FAILED(result)) {
            return failHrOrDeviceRemoved("Set D3D12 fence event", result);
        }
        const DWORD waitResult = WaitForSingleObject(fenceEvent, kFenceTimeoutMs);
        const std::uint64_t postCompleted = fence->GetCompletedValue();
        const HRESULT removedReason = device ? device->GetDeviceRemovedReason() : S_OK;
        if (postCompleted == std::numeric_limits<std::uint64_t>::max() || FAILED(removedReason)) {
            return markDeviceRemoved("D3D12 fence wait observed device removal",
                                     FAILED(removedReason) ? removedReason
                                                           : DXGI_ERROR_DEVICE_REMOVED);
        }
        if (waitResult == WAIT_OBJECT_0) {
            return true;
        }
        char msg[256]{};
        std::snprintf(msg, sizeof(msg),
                      "Bounded D3D12 fence wait failed (wait=%lu, deviceRemoved=0x%08X)",
                      static_cast<unsigned long>(waitResult),
                      static_cast<unsigned int>(removedReason));
        invalidatePassCache();
        return fail(msg);
    }

    bool waitForQueue() {
        if (!queue || !fence) return true;
        if (device) {
            const HRESULT preReason = device->GetDeviceRemovedReason();
            if (FAILED(preReason)) {
                return markDeviceRemoved("waitForQueue pre-check", preReason);
            }
        }
        const std::uint64_t value = ++fenceValue;
        const HRESULT result = queue->Signal(fence.Get(), value);
        if (FAILED(result)) {
            return failHrOrDeviceRemoved("Signal D3D12 fence", result);
        }
        return waitForFenceValue(value);
    }

    bool executeAndWait(OpenCommandListGuard& listGuard) {
        listGuard.disarm();
        const HRESULT result = commandList->Close();
        if (FAILED(result)) {
            return failHrOrDeviceRemoved("Close D3D12 command list", result);
        }
        if (!waitForSharedPipelineOrder()) {
            return false;
        }
        ID3D12CommandList* lists[]{commandList.Get()};
        queue->ExecuteCommandLists(1, lists);
        const std::uint64_t targetFence = ++fenceValue;
        const HRESULT sigHr = queue->Signal(fence.Get(), targetFence);
        if (FAILED(sigHr)) {
            return failHrOrDeviceRemoved("Signal D3D12 fence", sigHr);
        }
        // Stamp leases strictly AFTER queue->Signal succeeds.
        markSharedPipelineSubmitted(targetFence);
        return waitForFenceValue(targetFence);
    }

    bool resetCommandList(OpenCommandListGuard& listGuard) {
        HRESULT result = allocator->Reset();
        if (SUCCEEDED(result)) {
            result = commandList->Reset(allocator.Get(), nullptr);
        }
        if (FAILED(result)) {
            return failHrOrDeviceRemoved("Reset D3D12 command list", result);
        }
        listGuard.arm(commandList.Get());
        return true;
    }

    bool createTexture(int textureWidth, int textureHeight, DXGI_FORMAT format,
                       D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initialState,
                       ComPtr<ID3D12Resource>& resource) {
        const auto description = textureDescription(textureWidth, textureHeight, format, flags);
        try {
            auto lease = session->pool->acquire(description, D3D12_HEAP_TYPE_DEFAULT,
                                                D3D12_HEAP_FLAG_NONE, initialState);
            resource = lease.get();
            leases.push_back(std::move(lease));
            return true;
        } catch (const std::exception& error) {
            if (device) {
                const HRESULT reason = device->GetDeviceRemovedReason();
                if (FAILED(reason)) {
                    return markDeviceRemoved("createTexture", reason);
                }
            }
            return fail(error.what());
        }
    }

    bool createBuffer(UINT64 size, D3D12_HEAP_TYPE heapType, D3D12_RESOURCE_STATES initialState,
                      ComPtr<ID3D12Resource>& resource, bool uav = false) {
        try {
            auto lease = session->pool->acquire(bufferDescription(size, uav), heapType,
                                                D3D12_HEAP_FLAG_NONE, initialState);
            resource = lease.get();
            leases.push_back(std::move(lease));
            return true;
        } catch (const std::exception& error) {
            if (device) {
                const HRESULT reason = device->GetDeviceRemovedReason();
                if (FAILED(reason)) {
                    return markDeviceRemoved("createBuffer", reason);
                }
            }
            return fail(error.what());
        }
    }

    void setLeaseState(ID3D12Resource* resource, D3D12_RESOURCE_STATES state) {
        for (auto& lease : leases)
            if (lease.get() == resource) lease.state(state);
    }

    bool recordZeroTexture(ID3D12Resource* texture, ComPtr<ID3D12Resource>& zeroUpload) {
        const D3D12_RESOURCE_DESC description = texture->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        UINT rows = 0;
        UINT64 rowSize = 0;
        UINT64 total = 0;
        device->GetCopyableFootprints(&description, 0, 1, 0, &footprint, &rows, &rowSize, &total);
        if (!createBuffer(total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                          zeroUpload)) {
            return false;
        }
        void* mapped = nullptr;
        const D3D12_RANGE readRange{0, 0};
        HRESULT result = zeroUpload->Map(0, &readRange, &mapped);
        if (FAILED(result) || !mapped) {
            return failHr("Map zero-guidance upload", result);
        }
        std::memset(mapped, 0, static_cast<std::size_t>(total));
        const D3D12_RANGE writtenRange{0, static_cast<SIZE_T>(total)};
        zeroUpload->Unmap(0, &writtenRange);

        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = texture;
        destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = zeroUpload.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        source.PlacedFootprint = footprint;
        const auto toCopy =
            transitionBarrier(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        commandList->ResourceBarrier(1, &toCopy);
        commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        const auto barrier =
            transitionBarrier(texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        commandList->ResourceBarrier(1, &barrier);
        return true;
    }

    bool chooseDevice() {
        session = g_deviceSession.lock();
        if (session) {
            const HRESULT reason =
                session->device ? session->device->GetDeviceRemovedReason() : E_FAIL;
            if (SUCCEEDED(reason) && session->pool && session->gpuPipeline) {
                device = session->device;
                syncSnapshot();
                writeDiagnosticLog("Reused shared D3D12 device/session");
                return true;
            }
            char msg[192]{};
            std::snprintf(msg, sizeof(msg),
                          "Discarding removed/incomplete shared D3D12 device/session (HRESULT 0x%08X)",
                          static_cast<unsigned int>(reason));
            writeDiagnosticLog(msg);
            g_deviceSession.reset();
            session.reset();
        }
        auto candidate = std::make_shared<SharedDeviceSession>();
        ComPtr<IDXGIFactory6> factory;
        HRESULT result = CreateDXGIFactory2(0, IID_PPV_ARGS(factory.ReleaseAndGetAddressOf()));
        if (FAILED(result)) {
            return failHr("Create DXGI factory", result);
        }

        for (UINT index = 0;; ++index) {
            ComPtr<IDXGIAdapter1> adapter;
            result =
                factory->EnumAdapterByGpuPreference(index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                    IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf()));
            if (result == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(result)) {
                continue;
            }
            DXGI_ADAPTER_DESC1 description{};
            if (FAILED(adapter->GetDesc1(&description)) || description.VendorId != 0x10DE ||
                (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
                continue;
            }
            result = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0,
                                       IID_PPV_ARGS(device.ReleaseAndGetAddressOf()));
            if (SUCCEEDED(result)) {
                constexpr std::uint64_t kMinPoolBudget = 2048ULL * 1024ULL * 1024ULL;
                constexpr std::uint64_t kMaxPoolBudget = 6144ULL * 1024ULL * 1024ULL;
                std::uint64_t poolBudget = kMinPoolBudget;
                ComPtr<IDXGIAdapter3> adapter3;
                if (SUCCEEDED(adapter.As(&adapter3))) {
                    DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
                    if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(
                            0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo)) &&
                        memInfo.Budget > 0) {
                        poolBudget = std::clamp<std::uint64_t>(memInfo.Budget * 45ULL / 100ULL,
                                                               kMinPoolBudget, kMaxPoolBudget);
                    }
                }

                candidate->device = device;
                candidate->adapterLuid = description.AdapterLuid;
                candidate->pool = std::make_shared<GpuResourcePool>(device.Get(), poolBudget);
                try {
                    candidate->gpuPipeline =
                        std::make_unique<NeuralGpuPipeline>(device.Get(), candidate->pool);
                } catch (const std::exception& e) {
                    const HRESULT reason = device->GetDeviceRemovedReason();
                    device.Reset();
                    candidate.reset();
                    if (FAILED(reason)) {
                        return markDeviceRemoved("Create shared NeuralGpuPipeline", reason);
                    }
                    return fail(std::string("Create shared NeuralGpuPipeline failed: ") + e.what());
                }

                char adapterName[256]{};
                WideCharToMultiByte(CP_UTF8, 0, description.Description, -1, adapterName,
                                    static_cast<int>(sizeof(adapterName)), nullptr, nullptr);
                writeDiagnosticLog(std::string("D3D12 adapter selected: ") + adapterName +
                                   " (shared pool budget=" +
                                   std::to_string(poolBudget / (1024ULL * 1024ULL)) + " MiB)");
                session = std::move(candidate);
                g_deviceSession = session;
                syncSnapshot();
                return true;
            }
        }
        return fail("No compatible NVIDIA D3D12 adapter was found");
    }

    bool createD3DObjects() {
        if (!session || !device || !session->gpuPipeline ||
            FAILED(device->GetDeviceRemovedReason())) {
            if (!chooseDevice()) {
                return false;
            }
        }
        D3D12_COMMAND_QUEUE_DESC queueDescription{};
        queueDescription.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        HRESULT result = device->CreateCommandQueue(&queueDescription,
                                                    IID_PPV_ARGS(queue.ReleaseAndGetAddressOf()));
        if (SUCCEEDED(result)) {
            result = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.ReleaseAndGetAddressOf()));
        }
        if (SUCCEEDED(result)) {
            result = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                               nullptr,
                                               IID_PPV_ARGS(commandList.ReleaseAndGetAddressOf()));
            if (SUCCEEDED(result)) {
                result = commandList->Close();
            }
        }
        if (SUCCEEDED(result)) {
            result = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(allocatorPhaseA.ReleaseAndGetAddressOf()));
        }
        if (SUCCEEDED(result)) {
            result = device->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocatorPhaseA.Get(), nullptr,
                IID_PPV_ARGS(commandListPhaseA.ReleaseAndGetAddressOf()));
            if (SUCCEEDED(result)) {
                result = commandListPhaseA->Close();
            }
        }
        if (SUCCEEDED(result)) {
            result = device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                         IID_PPV_ARGS(fence.ReleaseAndGetAddressOf()));
        }
        if (FAILED(result)) {
            return failHrOrDeviceRemoved("Create D3D12 command objects", result);
        }
        if (fenceEvent) {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent) return fail("Create D3D12 fence event failed");
        syncSnapshot();
        return true;
    }

    bool createFrameResources() {
        const bool scaled = (targetWidth != width || targetHeight != height);
        if (!createTexture(width, height, DXGI_FORMAT_R8G8B8A8_UNORM,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                           proxyFull)) {
            return false;
        }
        if (scaled) {
            if (!createTexture(targetWidth, targetHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                               D3D12_RESOURCE_STATE_COMMON, input)) {
                return false;
            }
        } else {
            input = proxyFull;
        }
        // CPU UPLOAD/READBACK transfer buffers and hostOutputDefault are allocated lazily
        // (ensureCpuTransferBuffers / ensureMotionUploadBuffers / ensureHostOutputDefault)
        // so the zero-copy CUDA path allocates 0 bytes of CPU staging memory.
        return createTexture(targetWidth, targetHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_COMMON, output) &&
               createTexture(targetWidth, targetHeight, DXGI_FORMAT_R16G16_FLOAT,
                             D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                             D3D12_RESOURCE_STATE_COMMON, motion) &&
               createTexture(targetWidth, targetHeight, DXGI_FORMAT_R32_FLOAT,
                             D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, depth);
    }

    bool initializeNgx() {
        DWORD sehCode = 0;
        NVSDK_NGX_Result ngxResult = NVSDK_NGX_Result_Success;
        if (!session->snippetInitialized) {
            const std::filesystem::path dllPath = resolveSnippetDllPath();
            const std::filesystem::path runtimeDirectory = dllPath.parent_path();
            const std::filesystem::path dataDirectory = applicationDataDirectory();
            std::error_code ignored;
            std::filesystem::create_directories(dataDirectory, ignored);

            if (!session->coreInitialized) {
                const std::string dllVersion = queryFileVersionString(dllPath.wstring());
                writeDiagnosticLog("NGX paths: dll=" + dllPath.string() + " (v" + dllVersion +
                                   "), data=" + dataDirectory.string());

                const std::wstring featurePath = runtimeDirectory.wstring();
                const wchar_t* paths[]{featurePath.c_str()};
                NVSDK_NGX_FeatureCommonInfo featureInfo{};
                featureInfo.PathListInfo.Path = paths;
                featureInfo.PathListInfo.Length = 1;

                ngxResult =
                    callCoreInitSafely(dataDirectory.c_str(), device.Get(), &featureInfo, &sehCode);
                if (sehCode || !ngxSucceeded(ngxResult)) {
                    return failNgx("NGX Core Init", ngxResult, sehCode);
                }
                session->coreInitialized = true;
                session->snippetVersion = dllVersion;
                writeDiagnosticLog("NGX Core Init succeeded");
            }

            if (!session->module) {
                HMODULE loaded = LoadLibraryExW(
                    dllPath.c_str(), nullptr,
                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
                if (!loaded) {
                    return fail("Load private nvngx_dlssnr.dll failed: " + dllPath.string());
                }
                session->module = loaded;
                if (session->snippetVersion.empty()) {
                    session->snippetVersion = queryFileVersionString(dllPath.wstring());
                }
                writeDiagnosticLog("Private DLSSNR runtime loaded: " + dllPath.string() + " (v" +
                                   session->snippetVersion + ")");
                session->init = getExport<SnippetInitExtFn>(loaded, "NVSDK_NGX_D3D12_Init_Ext");
                session->create =
                    getExport<CreateFeatureFn>(loaded, "NVSDK_NGX_D3D12_CreateFeature");
                session->evaluate =
                    getExport<EvaluateFeatureFn>(loaded, "NVSDK_NGX_D3D12_EvaluateFeature");
                session->release =
                    getExport<ReleaseFeatureFn>(loaded, "NVSDK_NGX_D3D12_ReleaseFeature");
                session->shutdown = getExport<ShutdownFn>(loaded, "NVSDK_NGX_D3D12_Shutdown1");
            }

            snippetModule = session->module;
            snippetInit = session->init;
            snippetCreate = session->create;
            snippetEvaluate = session->evaluate;
            snippetRelease = session->release;
            snippetShutdown = session->shutdown;
            if (!snippetInit || !snippetCreate || !snippetEvaluate || !snippetRelease ||
                !snippetShutdown) {
                return fail("Private DLSSNR runtime exports are incomplete");
            }

            if (!session->hook) {
                void** slot = nullptr;
                if (!installSnippetCallerCompatibility(snippetModule, &slot)) {
                    return fail("Install DLSSNR caller compatibility hook failed");
                }
                session->hook = slot;
            }
            snippetIatSlot = session->hook;

            ngxResult =
                callSnippetInitSafely(snippetInit, dataDirectory.c_str(), device.Get(), &sehCode);
            if (sehCode || !ngxSucceeded(ngxResult)) {
                return failNgx("DLSSNR Init_Ext", ngxResult, sehCode);
            }
            session->snippetInitialized = true;
            writeDiagnosticLog("DLSSNR Init_Ext succeeded (version=" + session->snippetVersion +
                               ")");
        } else {
            snippetModule = session->module;
            snippetInit = session->init;
            snippetCreate = session->create;
            snippetEvaluate = session->evaluate;
            snippetRelease = session->release;
            snippetShutdown = session->shutdown;
            snippetIatSlot = session->hook;
        }

        ngxResult = callAllocateParametersSafely(&parameters, &sehCode);
        if (sehCode || !ngxSucceeded(ngxResult) || !parameters) {
            return failNgx("NGX AllocateParameters", ngxResult, sehCode);
        }
        if (!setCreateParametersSafely(parameters, static_cast<unsigned int>(targetWidth),
                                       static_cast<unsigned int>(targetHeight),
                                       static_cast<int>(modelPreset), &sehCode)) {
            return failNgx("Set Feature 18 creation parameters",
                           NVSDK_NGX_Result_FAIL_PlatformError, sehCode);
        }

        OpenCommandListGuard listGuard;
        if (!resetCommandList(listGuard)) {
            return false;
        }
        ComPtr<ID3D12Resource> zeroMotion;
        ComPtr<ID3D12Resource> zeroDepth;
        if (!recordZeroTexture(motion.Get(), zeroMotion) ||
            !recordZeroTexture(depth.Get(), zeroDepth)) {
            return false;
        }
        ngxResult = callCreateFeatureSafely(snippetCreate, commandList.Get(), parameters, &feature,
                                            &sehCode);
        if (sehCode || !ngxSucceeded(ngxResult) || !feature) {
            return failNgx("Feature 18 CreateFeature", ngxResult, sehCode);
        }
        setLeaseState(motion.Get(), D3D12_RESOURCE_STATE_COMMON);
        setLeaseState(depth.Get(), D3D12_RESOURCE_STATE_COMMON);
        if (!executeAndWait(listGuard)) return false;

        auto* zeroMotionUpload = zeroMotion.Get();
        auto* depthUpload = zeroDepth.Get();
        zeroMotion.Reset();
        zeroDepth.Reset();
        std::erase_if(leases, [=](const GpuResourcePool::Lease& lease) {
            return lease.get() == zeroMotionUpload || lease.get() == depthUpload;
        });
        syncSnapshot();
        writeDiagnosticLog("Feature 18 CreateFeature succeeded (" + std::to_string(targetWidth) +
                           "x" + std::to_string(targetHeight) +
                           ", modelPreset=" + std::to_string(static_cast<int>(modelPreset)) + ")");
        return true;
    }

    bool initialize(int requestedWidth, int requestedHeight, const Feature18Settings& requested) {
        auto cleanupOnFailure = [&]() {
            const std::string savedError = lastError;
            const bool wasRemoved = deviceRemoved.load(std::memory_order_acquire) ||
                                    (device && FAILED(device->GetDeviceRemovedReason()));
            if (wasRemoved || !session || !device || !queue) {
                shutdown();
            } else {
                releaseFeatureResources(false);
            }
            lastError = savedError;
            deviceRemoved.store(wasRemoved, std::memory_order_release);
            failureLatched = true;
            syncSnapshot();
            return false;
        };

        try {
            const auto [tw, th] = computeInferenceExtent(requestedWidth, requestedHeight,
                                                         requested.inferenceScalePercent);
            width = requestedWidth;
            height = requestedHeight;
            targetWidth = tw;
            targetHeight = th;
            modelPreset = requested.modelPreset;
            passCount = requested.passCount;
            lastError.clear();
            deviceRemoved.store(false, std::memory_order_release);
            needsNgxReset = true;
            invalidatePassCache();

            writeDiagnosticLog("Initialize requested: source=" + std::to_string(width) + "x" +
                               std::to_string(height) + ", target=" + std::to_string(targetWidth) +
                               "x" + std::to_string(targetHeight) +
                               ", modelPreset=" + std::to_string(static_cast<int>(modelPreset)) +
                               ", passes=" + std::to_string(passCount));

            const bool reuseD3DObjects =
                session && session->gpuPipeline && device && queue && allocator && commandList &&
                allocatorPhaseA && commandListPhaseA && fence && fenceEvent &&
                SUCCEEDED(device->GetDeviceRemovedReason());
            if ((!reuseD3DObjects && !createD3DObjects()) || !createFrameResources() ||
                !initializeNgx()) {
                return cleanupOnFailure();
            }

            if (passCount > 1) {
                OpenCommandListGuard listGuard;
                if (!resetCommandList(listGuard)) return cleanupOnFailure();
                for (int i = 0; i < passCount - 1; ++i) {
                    auto& p = passes[static_cast<std::size_t>(i)];
                    DWORD seh = 0;
                    if (!createTexture(targetWidth, targetHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                                       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                       D3D12_RESOURCE_STATE_COMMON, p.output))
                        return cleanupOnFailure();
                    auto result = callAllocateParametersSafely(&p.parameters, &seh);
                    if (seh || !ngxSucceeded(result) || !p.parameters) {
                        failNgx("Allocate extra pass parameters", result, seh);
                        return cleanupOnFailure();
                    }
                    if (!setCreateParametersSafely(p.parameters, static_cast<unsigned>(targetWidth),
                                                   static_cast<unsigned>(targetHeight),
                                                   static_cast<int>(modelPreset), &seh)) {
                        failNgx("Configure extra pass", NVSDK_NGX_Result_FAIL_PlatformError, seh);
                        return cleanupOnFailure();
                    }
                    result = callCreateFeatureSafely(snippetCreate, commandList.Get(), p.parameters,
                                                     &p.feature, &seh);
                    if (seh || !ngxSucceeded(result) || !p.feature) {
                        failNgx("Create extra NR pass", result, seh);
                        return cleanupOnFailure();
                    }
                }
                if (!executeAndWait(listGuard)) return cleanupOnFailure();
            }
            initialized = true;
            failureLatched = false;
            needsNgxReset = true;
            deviceRemoved.store(false, std::memory_order_release);
            lastError.clear();
            syncSnapshot();
            writeDiagnosticLog("Feature 18 D3D12 session initialized");
            return true;
        } catch (const std::exception& e) {
            if (device && FAILED(device->GetDeviceRemovedReason())) {
                markDeviceRemoved("initialize exception", device->GetDeviceRemovedReason());
            } else {
                fail(e.what());
            }
            return cleanupOnFailure();
        } catch (...) {
            fail("Unhandled unknown exception during Feature18Runtime::initialize");
            return cleanupOnFailure();
        }
    }

    void releaseFeatureResources(bool devRemoved = false) noexcept {
        invalidatePassCache();
        if (queue && fence && !devRemoved) {
            waitForQueue();
        }
        for (auto& p : passes) {
            DWORD seh = 0;
            if (p.feature && snippetRelease)
                callReleaseFeatureSafely(snippetRelease, p.feature, &seh);
            if (p.parameters) callDestroyParametersSafely(p.parameters, &seh);
            p.feature = nullptr;
            p.parameters = nullptr;
            p.output.Reset();
        }
        if (feature && snippetRelease) {
            DWORD sehCode = 0;
            callReleaseFeatureSafely(snippetRelease, feature, &sehCode);
            feature = nullptr;
        }
        if (parameters) {
            DWORD sehCode = 0;
            callDestroyParametersSafely(parameters, &sehCode);
            parameters = nullptr;
        }
        if (mappedHostInput && hostInputUpload) {
            const D3D12_RANGE noWrite{0, 0};
            hostInputUpload->Unmap(0, &noWrite);
        }
        mappedHostInput = nullptr;
        if (mappedMotionBuf && motionBufUpload) {
            const D3D12_RANGE noWrite{0, 0};
            motionBufUpload->Unmap(0, &noWrite);
        }
        mappedMotionBuf = nullptr;
        if (mappedConfBuf && confBufUpload) {
            const D3D12_RANGE noWrite{0, 0};
            confBufUpload->Unmap(0, &noWrite);
        }
        mappedConfBuf = nullptr;

        if (session) {
            if (session->lastLaminarOwner == this) {
                if (session->laminarFlow) session->laminarFlow->reset();
                session->lastLaminarOwner = nullptr;
            }
            if (session->lastGpuOwner == this) {
                if (session->gpuPipeline) session->gpuPipeline->resetScratch();
                session->lastGpuFence.Reset();
                session->lastGpuFenceValue = 0;
                session->lastGpuOwner = nullptr;
            }
        }
        gpuFullMotionBuf.Reset();
        tempDeltaOutBuf.Reset();
        tempGuideBuf.Reset();
        tempCurrentBuf.Reset();
        gpuFullMotionValid = false;
        tempDeltaOutValid = false;
        proxyReadback.Reset();
        confBufUpload.Reset();
        motionBufUpload.Reset();
        hostOutputReadback.Reset();
        hostOutputDefault.Reset();
        hostInputUpload.Reset();
        depth.Reset();
        motion.Reset();
        output.Reset();
        input.Reset();
        proxyFull.Reset();
        leases.clear();
        initialized = false;
        needsNgxReset = true;
        evaluateCount = 0;
        width = 0;
        height = 0;
        targetWidth = 0;
        targetHeight = 0;
        syncSnapshot();
    }

    void shutdown() noexcept {
        const bool devRemoved = deviceRemoved.load(std::memory_order_acquire) ||
                                (device && FAILED(device->GetDeviceRemovedReason()));
        if (devRemoved) {
            if (auto current = g_deviceSession.lock(); current == session) {
                g_deviceSession.reset();
            }
        }
        releaseFeatureResources(devRemoved);
        snippetModule = nullptr;
        snippetInit = nullptr;
        snippetCreate = nullptr;
        snippetEvaluate = nullptr;
        snippetRelease = nullptr;
        snippetShutdown = nullptr;
        snippetIatSlot = nullptr;

        commandListPhaseA.Reset();
        allocatorPhaseA.Reset();
        commandList.Reset();
        allocator.Reset();
        queue.Reset();
        fence.Reset();
        device.Reset();
        if (session && session->pool) {
            session->pool->trimCompleted();
        }
        // Clear snapshot refs before dropping session so no external reader retains
        // the last ID3D12Device/pool reference across SharedDeviceSession teardown.
        syncSnapshot();
        session.reset();
        if (fenceEvent) {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }
    }

    // Core GPU command recording used by both CPU-upload path and CUDA-shared-buffer path.
    bool recordPipeline(ID3D12Resource* hostInputRes, ID3D12Resource* hostOutputRes,
                        const Feature18Settings& settings, const NeuralPostOptions& postOpts,
                        bool resetHistory, bool hasMotion, bool hasConfidence,
                        int startPassIndex, bool returnNeuralProxy,
                        const GpuSparseNvofInput* sparseNvof = nullptr,
                        const GpuTemporalInput* gpuTemporal = nullptr,
                        bool proxyAlreadyPrepared = false,
                        ID3D12Resource* laminarMotionTex = nullptr,
                        const GpuFrameCacheKey* cacheKey = nullptr) {
        auto* gpuPipeline = sharedPipeline();
        if (!gpuPipeline) {
            return fail("Shared NeuralGpuPipeline unavailable");
        }
        const bool scaled = (targetWidth != width || targetHeight != height);

        const bool useGpuTemporal =
            (!returnNeuralProxy && gpuTemporal && gpuTemporal->enabled && gpuTemporal->recordCallback);
        const bool useSparseNvof = (sparseNvof != nullptr && sparseNvof->fwdSparse != nullptr);
        const bool useLaminarMotion = (laminarMotionTex != nullptr);
        const bool reuseTemporalDelta =
            (useGpuTemporal && gpuTemporal->reuseLastDelta && tempDeltaOutValid &&
             startPassIndex >= passCount);

        if (reuseTemporalDelta) {
            auto deltaToSrv =
                transitionBarrier(tempDeltaOutBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            commandList->ResourceBarrier(1, &deltaToSrv);

            gpuPipeline->recordApplyOutputView(commandList.Get(), hostInputRes,
                                               tempDeltaOutBuf.Get(), hostOutputRes, width, height,
                                               postOpts, true);

            auto deltaToUav =
                transitionBarrier(tempDeltaOutBuf.Get(),
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            commandList->ResourceBarrier(1, &deltaToUav);
            return true;
        }

        // 1. Encode host float4 -> ProxyFull (only if we need to run >= 1 pass and not prepared in Phase A)
        if (startPassIndex == 0 && !proxyAlreadyPrepared) {
            auto proxyToUav = transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            commandList->ResourceBarrier(1, &proxyToUav);
            gpuPipeline->recordEncodeHostToProxy(commandList.Get(), hostInputRes, proxyFull.Get(),
                                                 nullptr, width, height, settings, postOpts);
            auto proxyToSrv =
                transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            commandList->ResourceBarrier(1, &proxyToSrv);

            if (scaled) {
                auto inToUav = transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                 D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                commandList->ResourceBarrier(1, &inToUav);
                gpuPipeline->recordDownsampleColor(commandList.Get(), proxyFull.Get(), input.Get(),
                                                   width, height, targetWidth, targetHeight);
                auto inToSrv =
                    transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                commandList->ResourceBarrier(1, &inToSrv);
            }
        } else {
            // Cache hit or Phase A already populated proxyFull & input in COMMON
            auto proxyToSrv = transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            commandList->ResourceBarrier(1, &proxyToSrv);
            if (scaled) {
                auto inToSrv = transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                commandList->ResourceBarrier(1, &inToSrv);
            }
        }

        if (useGpuTemporal && !ensureGpuTemporalScratch()) {
            return false;
        }
        bool passFullMotionToTemporal = false;

        // 2. Run NGX passes [startPassIndex .. passCount - 1]
        if (startPassIndex < passCount) {
            const bool reuseCachedMotion =
                (startPassIndex > 0 && !useLaminarMotion && !useSparseNvof);
            if (!reuseCachedMotion) {
                gpuFullMotionValid = false;
            }
            const bool needNvofFullMotion =
                useGpuTemporal && gpuTemporal->needsMotion && useSparseNvof;
            const bool needLaminarFullMotion =
                useGpuTemporal && gpuTemporal->needsMotion && useLaminarMotion;

            if (reuseCachedMotion) {
                // Partial Pass-Suffix Cache hit (e.g. paused Pass 2/3 tweak): preserve resident
                // motion.Get() from Pass 1 instead of overwriting it with zeros.
                D3D12_RESOURCE_BARRIER beforeNgx[2]{
                    transitionBarrier(motion.Get(), D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                    transitionBarrier(depth.Get(), D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                };
                commandList->ResourceBarrier(2, beforeNgx);

                if (useGpuTemporal && gpuTemporal->needsMotion) {
                    if (gpuFullMotionValid && gpuFullMotionBuf) {
                        passFullMotionToTemporal = true;
                    } else if (cacheKey && cacheKey->valid && cacheKey->flowMethod != 0 &&
                               cacheKey->hasRef) {
                        gpuPipeline->recordCopyMotionTexToBuffer(
                            commandList.Get(), motion.Get(), gpuFullMotionBuf.Get(), targetWidth,
                            targetHeight, width, height);
                        gpuFullMotionValid = true;
                        passFullMotionToTemporal = true;
                    }
                }
            } else if (useLaminarMotion) {
                D3D12_RESOURCE_BARRIER copyIn[2]{
                    transitionBarrier(laminarMotionTex, D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_STATE_COPY_SOURCE),
                    transitionBarrier(motion.Get(), D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_STATE_COPY_DEST),
                };
                commandList->ResourceBarrier(2, copyIn);
                commandList->CopyResource(motion.Get(), laminarMotionTex);

                D3D12_RESOURCE_BARRIER afterCopy[3]{
                    transitionBarrier(laminarMotionTex, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                      D3D12_RESOURCE_STATE_COMMON),
                    transitionBarrier(motion.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                    transitionBarrier(depth.Get(), D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                };
                commandList->ResourceBarrier(3, afterCopy);

                if (needLaminarFullMotion) {
                    gpuPipeline->recordCopyMotionTexToBuffer(
                        commandList.Get(), motion.Get(), gpuFullMotionBuf.Get(), targetWidth,
                        targetHeight, width, height);
                    gpuFullMotionValid = true;
                    passFullMotionToTemporal = true;
                }
            } else {
                auto motionToUav = transitionBarrier(motion.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                commandList->ResourceBarrier(1, &motionToUav);
                if (useSparseNvof) {
                    gpuPipeline->recordDensifyNvofToMotion(
                        commandList.Get(), sparseNvof->fwdSparse, sparseNvof->bwdSparse,
                        sparseNvof->fwdCost, sparseNvof->bwdCost, motion.Get(),
                        needNvofFullMotion ? gpuFullMotionBuf.Get() : nullptr, width, height,
                        targetWidth, targetHeight, sparseNvof->grid, sparseNvof->bidirectional,
                        sparseNvof->costEnabled);
                    if (needNvofFullMotion) {
                        gpuFullMotionValid = true;
                        passFullMotionToTemporal = true;
                    }
                } else {
                    gpuPipeline->recordDownsampleGuidance(
                        commandList.Get(), motionBufUpload.Get(), confBufUpload.Get(), motion.Get(),
                        width, height, targetWidth, targetHeight, hasMotion, hasConfidence);
                    if (hasMotion && motionBufUpload && useGpuTemporal && gpuTemporal->needsMotion) {
                        const UINT64 motionBytes = static_cast<UINT64>(width) * height * 8ULL;
                        auto fullToCopy = transitionBarrier(
                            gpuFullMotionBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_COPY_DEST);
                        commandList->ResourceBarrier(1, &fullToCopy);
                        commandList->CopyBufferRegion(gpuFullMotionBuf.Get(), 0,
                                                      motionBufUpload.Get(), 0, motionBytes);
                        auto fullToUav = transitionBarrier(
                            gpuFullMotionBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        commandList->ResourceBarrier(1, &fullToUav);
                        gpuFullMotionValid = true;
                        passFullMotionToTemporal = true;
                    }
                }

                D3D12_RESOURCE_BARRIER beforeNgx[2]{
                    transitionBarrier(motion.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                    transitionBarrier(depth.Get(), D3D12_RESOURCE_STATE_COMMON,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                };
                commandList->ResourceBarrier(2, beforeNgx);
            }

            ID3D12Resource* previous =
                startPassIndex == 0
                    ? input.Get()
                    : (startPassIndex == 1 ? output.Get()
                                           : passes[static_cast<std::size_t>(startPassIndex - 2)]
                                                 .output.Get());
            if (startPassIndex > 0) {
                auto prevToSrv = transitionBarrier(previous, D3D12_RESOURCE_STATE_COMMON,
                                                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                commandList->ResourceBarrier(1, &prevToSrv);
            }

            for (int index = startPassIndex; index < passCount; ++index) {
                Feature18Settings passSettings = settings;
                auto* params = index == 0 ? parameters : passes[static_cast<std::size_t>(index - 1)].parameters;
                auto* handle = index == 0 ? feature : passes[static_cast<std::size_t>(index - 1)].feature;
                ID3D12Resource* currentOut =
                    index == 0 ? output.Get() : passes[static_cast<std::size_t>(index - 1)].output.Get();

                if (index > 0) {
                    const auto& p = settings.additionalPasses[static_cast<std::size_t>(index - 1)];
                    passSettings.uiCorrection = p.uiCorrection;
                    passSettings.style = p.style;
                    passSettings.intensity = p.intensity;
                    passSettings.localToneStrength = p.localToneStrength;
                    passSettings.localStructureStrength = p.localStructureStrength;
                    passSettings.skinStructureStrength = p.skinStructureStrength;
                    passSettings.useAutoMask = p.useAutoMask;
                }

                auto outToUav = transitionBarrier(currentOut, D3D12_RESOURCE_STATE_COMMON,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                commandList->ResourceBarrier(1, &outToUav);

                DWORD sehCode = 0;
                if (!setEvaluateParametersSafely(
                        params, previous, currentOut, motion.Get(), depth.Get(),
                        static_cast<unsigned>(targetWidth), static_cast<unsigned>(targetHeight),
                        &passSettings, resetHistory, &sehCode)) {
                    return failNgx("Set NR pass parameters", NVSDK_NGX_Result_FAIL_PlatformError,
                                   sehCode);
                }
                const auto result = callEvaluateFeatureSafely(snippetEvaluate, commandList.Get(),
                                                              handle, params, &sehCode);
                if (sehCode || !ngxSucceeded(result)) {
                    return failNgx(("Evaluate NR pass " + std::to_string(index + 1)).c_str(), result,
                                   sehCode);
                }

                // Transition currentOut -> SRV for either next pass or PrepareResidual
                auto outToSrv =
                    transitionBarrier(currentOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                commandList->ResourceBarrier(1, &outToSrv);

                if (index > startPassIndex) {
                    // Previous intermediate pass output back to COMMON
                    auto prevBack =
                        transitionBarrier(previous, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                          D3D12_RESOURCE_STATE_COMMON);
                    commandList->ResourceBarrier(1, &prevBack);
                } else if (startPassIndex > 0) {
                    auto prevBack =
                        transitionBarrier(previous, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                          D3D12_RESOURCE_STATE_COMMON);
                    commandList->ResourceBarrier(1, &prevBack);
                }
                previous = currentOut;
            }

            D3D12_RESOURCE_BARRIER afterNgx[2]{
                transitionBarrier(motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
                transitionBarrier(depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
            };
            commandList->ResourceBarrier(2, afterNgx);
        } else {
            // Full pass-suffix cache hit: transition final pass output COMMON -> SRV
            ID3D12Resource* finalPassOut =
                passCount == 1 ? output.Get()
                               : passes[static_cast<std::size_t>(passCount - 2)].output.Get();
            auto toSrv = transitionBarrier(finalPassOut, D3D12_RESOURCE_STATE_COMMON,
                                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            commandList->ResourceBarrier(1, &toSrv);

            if (useGpuTemporal && gpuTemporal->needsMotion) {
                if (gpuFullMotionValid && gpuFullMotionBuf) {
                    passFullMotionToTemporal = true;
                } else if (cacheKey && cacheKey->valid && cacheKey->flowMethod != 0 &&
                           cacheKey->hasRef) {
                    auto motToSrv = transitionBarrier(
                        motion.Get(), D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    commandList->ResourceBarrier(1, &motToSrv);
                    gpuPipeline->recordCopyMotionTexToBuffer(
                        commandList.Get(), motion.Get(), gpuFullMotionBuf.Get(), targetWidth,
                        targetHeight, width, height);
                    auto motToCommon = transitionBarrier(
                        motion.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COMMON);
                    commandList->ResourceBarrier(1, &motToCommon);
                    gpuFullMotionValid = true;
                    passFullMotionToTemporal = true;
                }
            }
        }

        ID3D12Resource* finalPassOut =
            passCount == 1 ? output.Get()
                           : passes[static_cast<std::size_t>(passCount - 2)].output.Get();

        // 3. Either readback raw neural proxy (legacy contract tests) OR run full GPU Detail+Upsample+Composite!
        if (returnNeuralProxy) {
            auto toCopy = transitionBarrier(finalPassOut,
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                            D3D12_RESOURCE_STATE_COPY_SOURCE);
            commandList->ResourceBarrier(1, &toCopy);
            D3D12_TEXTURE_COPY_LOCATION dstLoc{};
            dstLoc.pResource = proxyReadback.Get();
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dstLoc.PlacedFootprint = proxyReadbackFootprint;
            D3D12_TEXTURE_COPY_LOCATION srcLoc{};
            srcLoc.pResource = finalPassOut;
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            commandList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

            D3D12_RESOURCE_BARRIER restore[3]{
                transitionBarrier(finalPassOut, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
                transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
                transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
            };
            commandList->ResourceBarrier(scaled ? 3 : 2, restore);
        } else if (useGpuTemporal) {
            NeuralPostOptions rawOpts = postOpts;
            rawOpts.outputView = 0;
            rawOpts.outputMix = 1.0f;
            gpuPipeline->recordDetailAndComposite(
                commandList.Get(), hostInputRes, proxyFull.Get(), input.Get(), finalPassOut,
                hostOutputDefault.Get(), width, height, targetWidth, targetHeight, settings,
                rawOpts);

            auto corrToSrv =
                transitionBarrier(hostOutputDefault.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            commandList->ResourceBarrier(1, &corrToSrv);

            gpuPipeline->recordPrepareTemporalInput(
                commandList.Get(), hostInputRes, hostOutputDefault.Get(), tempCurrentBuf.Get(),
                tempGuideBuf.Get(), width, height, settings, gpuTemporal->isFlowPlus);

            D3D12_RESOURCE_BARRIER tempToSrv[3]{
                transitionBarrier(tempCurrentBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                transitionBarrier(tempGuideBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                transitionBarrier(gpuFullMotionBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
            };
            commandList->ResourceBarrier(passFullMotionToTemporal ? 3 : 2, tempToSrv);

            // When markSubmittedCallback is provided, pass (nullptr, 0) here and stamp
            // TemporalGpu leases strictly after queue->Signal succeeds.
            const bool deferTemporalStamp = static_cast<bool>(gpuTemporal->markSubmittedCallback);
            gpuTemporal->recordCallback(
                commandList.Get(), tempCurrentBuf.Get(), tempGuideBuf.Get(),
                passFullMotionToTemporal ? gpuFullMotionBuf.Get() : nullptr, tempDeltaOutBuf.Get(),
                deferTemporalStamp ? nullptr : fence.Get(),
                deferTemporalStamp ? 0 : (fenceValue + 1));
            tempDeltaOutValid = true;

            auto deltaToSrv =
                transitionBarrier(tempDeltaOutBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            commandList->ResourceBarrier(1, &deltaToSrv);

            gpuPipeline->recordApplyOutputView(commandList.Get(), hostInputRes,
                                               tempDeltaOutBuf.Get(), hostOutputRes, width, height,
                                               postOpts, true);

            D3D12_RESOURCE_BARRIER restoreTemp[5]{
                transitionBarrier(hostOutputDefault.Get(),
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                transitionBarrier(tempCurrentBuf.Get(),
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                transitionBarrier(tempGuideBuf.Get(),
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                transitionBarrier(tempDeltaOutBuf.Get(),
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                transitionBarrier(gpuFullMotionBuf.Get(),
                                  D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
            };
            commandList->ResourceBarrier(passFullMotionToTemporal ? 5 : 4, restoreTemp);

            D3D12_RESOURCE_BARRIER restore[3]{
                transitionBarrier(finalPassOut, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
                transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
                transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
            };
            commandList->ResourceBarrier(scaled ? 3 : 2, restore);
        } else {
            tempDeltaOutValid = false;
            gpuPipeline->recordDetailAndComposite(
                commandList.Get(), hostInputRes, proxyFull.Get(), input.Get(), finalPassOut,
                hostOutputRes, width, height, targetWidth, targetHeight, settings, postOpts);

            D3D12_RESOURCE_BARRIER restore[3]{
                transitionBarrier(finalPassOut, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
                transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
                transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                  D3D12_RESOURCE_STATE_COMMON),
            };
            commandList->ResourceBarrier(scaled ? 3 : 2, restore);
        }
        return true;
    }

    int computeStartPassIndex(bool resetHistory, bool hasMotion,
                              const std::array<unsigned char, 32>& srcDigest,
                              const std::array<unsigned char, 32>& motDigest,
                              const Feature18Settings& settings) noexcept {
        if (resetHistory || !cacheValid || cachedHasMotion != hasMotion ||
            cachedSourceDigest != srcDigest || (hasMotion && cachedMotionDigest != motDigest) ||
            cachedEncoding != extractEncodingKey(settings)) {
            return 0;
        }
        int matched = 0;
        const int limit = std::min(passCount, cachedPassCount);
        for (int i = 0; i < limit; ++i) {
            if (cachedPasses[static_cast<std::size_t>(i)] == extractPassSignature(settings, i)) {
                ++matched;
            } else {
                break;
            }
        }
        return matched;
    }

    void commitPassCache(bool hasMotion, const std::array<unsigned char, 32>& srcDigest,
                         const std::array<unsigned char, 32>& motDigest,
                         const Feature18Settings& settings) noexcept {
        cacheValid = true;
        cachedHasMotion = hasMotion;
        cachedSourceDigest = srcDigest;
        cachedMotionDigest = motDigest;
        cachedEncoding = extractEncodingKey(settings);
        cachedPassCount = passCount;
        for (int i = 0; i < passCount; ++i) {
            cachedPasses[static_cast<std::size_t>(i)] = extractPassSignature(settings, i);
        }
    }

    bool evaluateCpu(const float* source, int sourceRowBytes, float* destination,
                     int destinationRowBytes, const Feature18Settings& settings,
                     const NeuralPostOptions& postOpts, bool resetHistory, bool returnNeuralProxy,
                     const float* motionTopLeft, const float* motionConfidenceTopLeft,
                     RuntimeTimings* timings) {
        try {
        if (device) {
            const HRESULT removedReason = device->GetDeviceRemovedReason();
            if (FAILED(removedReason)) {
                return markDeviceRemoved("evaluateCpu pre-check", removedReason);
            }
        }
        using Clock = std::chrono::steady_clock;
        const auto preparationStart = Clock::now();
        const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
        const std::size_t rowFloatCount = static_cast<std::size_t>(width) * 4;
        const std::size_t rowBytes = rowFloatCount * sizeof(float);
        const bool hasMotion = (motionTopLeft != nullptr);
        const bool hasConfidence = (hasMotion && motionConfidenceTopLeft != nullptr);
        const bool effectiveReset = resetHistory || needsNgxReset;

        if (!ensureCpuTransferBuffers(returnNeuralProxy)) return false;
        if (hasMotion && !ensureMotionUploadBuffers(hasConfidence)) return false;

        // Fast parallel fingerprint on cacheable CPU source (NEVER read back from write-combined upload heap!)
        std::array<unsigned char, 32> srcDigest{};
        if (sourceRowBytes == static_cast<int>(rowBytes)) {
            srcDigest = fastHashSpan(std::span<const float>(source, pixelCount * 4));
        } else {
            // Packed hash when source has non-trivial row stride (negative or padded)
            std::vector<float> rowHashes(static_cast<std::size_t>(height) * 8);
            parallelRows(height, pixelCount, [&](int y) noexcept {
                const auto* srcRow = reinterpret_cast<const float*>(
                    reinterpret_cast<const std::byte*>(source) +
                    static_cast<std::ptrdiff_t>(y) * sourceRowBytes);
                const auto h = fastHashSpan(std::span<const float>(srcRow, rowFloatCount));
                std::memcpy(rowHashes.data() + static_cast<std::size_t>(y) * 8, h.data(), 32);
            });
            srcDigest = fastHashSpan(std::span<const float>(rowHashes));
        }
        const std::array<unsigned char, 32> motDigest =
            hasMotion ? fastHashSpan(std::span<const float>(motionTopLeft, pixelCount * 2))
                      : std::array<unsigned char, 32>{};
        const int startPass =
            computeStartPassIndex(effectiveReset, hasMotion, srcDigest, motDigest, settings);

        // Stream host float4 rows into write-combined upload buffer in parallel
        // (skip upload on full pass-cache hit? No, CompositeToHostVertical reads hostInput!)
        parallelRows(height, pixelCount, [&](int y) noexcept {
            const auto* srcRow = reinterpret_cast<const std::byte*>(source) +
                                 static_cast<std::ptrdiff_t>(y) * sourceRowBytes;
            std::memcpy(mappedHostInput + static_cast<std::size_t>(y) * rowFloatCount, srcRow,
                        rowBytes);
        });

        if (hasMotion) {
            std::memcpy(mappedMotionBuf, motionTopLeft, pixelCount * 2 * sizeof(float));
            if (hasConfidence) {
                std::memcpy(mappedConfBuf, motionConfidenceTopLeft, pixelCount * sizeof(float));
            }
        }

        OpenCommandListGuard listGuard;
        if (!resetCommandList(listGuard)) return false;
        if (!recordPipeline(hostInputUpload.Get(), hostOutputDefault.Get(), settings, postOpts,
                            effectiveReset, hasMotion, hasConfidence, startPass,
                            returnNeuralProxy)) {
            return false;
        }

        if (!returnNeuralProxy) {
            auto outToCopy =
                transitionBarrier(hostOutputDefault.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_COPY_SOURCE);
            commandList->ResourceBarrier(1, &outToCopy);
            commandList->CopyBufferRegion(hostOutputReadback.Get(), 0, hostOutputDefault.Get(), 0,
                                          pixelCount * 16ULL);
            auto outBack =
                transitionBarrier(hostOutputDefault.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            commandList->ResourceBarrier(1, &outBack);
        }

        const auto submitStart = Clock::now();
        if (timings) {
            timings->prepareMs =
                std::chrono::duration<double, std::milli>(submitStart - preparationStart).count();
            timings->passCacheHit = (startPass >= passCount);
            timings->passesExecuted = std::max(0, passCount - startPass);
        }

        if (!executeAndWait(listGuard)) return false;
        if (startPass < passCount) {
            needsNgxReset = false;
        }
        commitPassCache(hasMotion, srcDigest, motDigest, settings);

        const auto readbackStart = Clock::now();
        if (timings) {
            timings->submitWaitMs =
                std::chrono::duration<double, std::milli>(readbackStart - submitStart).count();
        }

        if (returnNeuralProxy) {
            void* mapped = nullptr;
            const UINT64 readSize =
                proxyReadbackFootprint.Offset +
                static_cast<UINT64>(proxyReadbackFootprint.Footprint.RowPitch) * (targetHeight - 1) +
                static_cast<UINT64>(targetWidth) * 4;
            const D3D12_RANGE range{0, static_cast<SIZE_T>(readSize)};
            if (FAILED(proxyReadback->Map(0, &range, &mapped)) || !mapped) {
                return fail("Map proxyReadback failed");
            }
            const auto* bytes = static_cast<const std::uint8_t*>(mapped);
            parallelRows(height, pixelCount, [&](int ofxY) noexcept {
                const int d3dY =
                    std::clamp((height - 1 - ofxY) * targetHeight / height, 0, targetHeight - 1);
                const auto* row =
                    bytes + static_cast<std::size_t>(d3dY) * proxyReadbackFootprint.Footprint.RowPitch;
                auto* dstRow = reinterpret_cast<float*>(
                    reinterpret_cast<std::byte*>(destination) +
                    static_cast<std::ptrdiff_t>(ofxY) * destinationRowBytes);
                for (int x = 0; x < width; ++x) {
                    const int sx = std::clamp(x * targetWidth / width, 0, targetWidth - 1);
                    dstRow[x * 4 + 0] = row[sx * 4 + 0] / 255.0f;
                    dstRow[x * 4 + 1] = row[sx * 4 + 1] / 255.0f;
                    dstRow[x * 4 + 2] = row[sx * 4 + 2] / 255.0f;
                    dstRow[x * 4 + 3] = 1.0f;
                }
            });
            const D3D12_RANGE noWrite{0, 0};
            proxyReadback->Unmap(0, &noWrite);
        } else {
            void* mapped = nullptr;
            const D3D12_RANGE range{0, static_cast<SIZE_T>(pixelCount * 16ULL)};
            if (FAILED(hostOutputReadback->Map(0, &range, &mapped)) || !mapped) {
                return fail("Map hostOutputReadback failed");
            }
            const auto* srcFloats = static_cast<const float*>(mapped);
            parallelRows(height, pixelCount, [&](int y) noexcept {
                auto* dstRow = reinterpret_cast<std::byte*>(destination) +
                               static_cast<std::ptrdiff_t>(y) * destinationRowBytes;
                std::memcpy(dstRow, srcFloats + static_cast<std::size_t>(y) * rowFloatCount,
                            rowBytes);
            });
            const D3D12_RANGE noWrite{0, 0};
            hostOutputReadback->Unmap(0, &noWrite);
        }

        if (timings) {
            timings->readbackMs =
                std::chrono::duration<double, std::milli>(Clock::now() - readbackStart).count();
        }
        ++evaluateCount;
        if (evaluateCount <= 3 || evaluateCount % 120 == 0) {
            writeDiagnosticLog("Feature 18 GPU Evaluate succeeded: frame=" +
                               std::to_string(evaluateCount) +
                               ", passesExecuted=" + std::to_string(std::max(0, passCount - startPass)) +
                               ", scale=" + std::to_string(settings.inferenceScalePercent) + "%");
        }
        return true;
        } catch (const std::exception& e) {
            if (device && FAILED(device->GetDeviceRemovedReason())) {
                return markDeviceRemoved("evaluateCpu exception", device->GetDeviceRemovedReason());
            }
            return fail(e.what());
        } catch (...) {
            return fail("Unhandled unknown exception during Feature18Runtime::evaluateCpu");
        }
    }

    int computeGpuStartPassIndex(const GpuFrameCacheKey* cacheKey, const Feature18Settings& settings,
                                 bool resetHistory) const noexcept {
        if (resetHistory || !gpuCacheValid || !cacheKey || !cacheKey->valid ||
            gpuCacheKey != *cacheKey || gpuCachedEncoding != extractEncodingKey(settings)) {
            return 0;
        }
        int matched = 0;
        const int limit = std::min(passCount, gpuCachedPassCount);
        for (int i = 0; i < limit; ++i) {
            if (gpuCachedPasses[static_cast<std::size_t>(i)] == extractPassSignature(settings, i)) {
                ++matched;
            } else {
                break;
            }
        }
        return matched;
    }

    void commitGpuPassCache(const GpuFrameCacheKey* cacheKey,
                            const Feature18Settings& settings) noexcept {
        if (!cacheKey || !cacheKey->valid) {
            gpuCacheValid = false;
            gpuCachedPassCount = 0;
            return;
        }
        gpuCacheValid = true;
        gpuCacheKey = *cacheKey;
        gpuCachedEncoding = extractEncodingKey(settings);
        gpuCachedPassCount = passCount;
        for (int i = 0; i < passCount; ++i) {
            gpuCachedPasses[static_cast<std::size_t>(i)] = extractPassSignature(settings, i);
        }
    }

    bool prepareProxyPhaseA(ID3D12Resource* sharedHostInput, ID3D12Resource* sharedRefInput,
                            ID3D12Resource* outCurrProxyRgba8, ID3D12Resource* outPrevProxyRgba8,
                            const Feature18Settings& settings, const NeuralPostOptions& postOpts,
                            ID3D12Fence* externalFence, std::uint64_t waitValue,
                            std::uint64_t signalValue) {
        try {
            auto* gpuPipeline = sharedPipeline();
            if (!gpuPipeline) return fail("Shared NeuralGpuPipeline unavailable");
            // Wait on previous frame before resetting Phase A allocator
            if (!waitForQueue()) return false;
            HRESULT hr = allocatorPhaseA->Reset();
            if (SUCCEEDED(hr)) {
                hr = commandListPhaseA->Reset(allocatorPhaseA.Get(), nullptr);
            }
            if (FAILED(hr)) return failHrOrDeviceRemoved("Reset Phase A command list", hr);
            OpenCommandListGuard listGuardA;
            listGuardA.arm(commandListPhaseA.Get());

            const bool scaled = (targetWidth != width || targetHeight != height);
            auto encodeAndPack = [&](ID3D12Resource* hostBuf, ID3D12Resource* outRgba8) {
                auto proxyToUav = transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                commandListPhaseA->ResourceBarrier(1, &proxyToUav);
                gpuPipeline->recordEncodeHostToProxy(commandListPhaseA.Get(), hostBuf,
                                                     proxyFull.Get(), nullptr, width, height,
                                                     settings, postOpts);
                auto proxyToSrv =
                    transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                commandListPhaseA->ResourceBarrier(1, &proxyToSrv);

                if (scaled) {
                    auto inToUav = transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    commandListPhaseA->ResourceBarrier(1, &inToUav);
                    gpuPipeline->recordDownsampleColor(commandListPhaseA.Get(), proxyFull.Get(),
                                                       input.Get(), width, height, targetWidth,
                                                       targetHeight);
                    auto inToSrv =
                        transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    commandListPhaseA->ResourceBarrier(1, &inToSrv);
                }

                gpuPipeline->recordPackProxyToLinearRgba8(commandListPhaseA.Get(),
                                                          scaled ? input.Get() : proxyFull.Get(),
                                                          outRgba8, targetWidth, targetHeight);

                D3D12_RESOURCE_BARRIER restore[2]{
                    transitionBarrier(proxyFull.Get(),
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                      D3D12_RESOURCE_STATE_COMMON),
                    transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                      D3D12_RESOURCE_STATE_COMMON),
                };
                commandListPhaseA->ResourceBarrier(scaled ? 2 : 1, restore);
            };

            if (sharedRefInput && outPrevProxyRgba8) {
                encodeAndPack(sharedRefInput, outPrevProxyRgba8);
            }
            encodeAndPack(sharedHostInput, outCurrProxyRgba8);

            listGuardA.disarm();
            hr = commandListPhaseA->Close();
            if (FAILED(hr)) return failHrOrDeviceRemoved("Close Phase A command list", hr);

            if (!waitForSharedPipelineOrder()) {
                return false;
            }
            if (externalFence && waitValue > 0) {
                const HRESULT waitHr = queue->Wait(externalFence, waitValue);
                if (FAILED(waitHr)) {
                    return failHrOrDeviceRemoved("Phase A queue wait on CUDA fence", waitHr);
                }
            }
            ID3D12CommandList* lists[]{commandListPhaseA.Get()};
            queue->ExecuteCommandLists(1, lists);
            const std::uint64_t internalFenceVal = ++fenceValue;
            const HRESULT internalSigHr = queue->Signal(fence.Get(), internalFenceVal);
            if (FAILED(internalSigHr)) {
                return failHrOrDeviceRemoved("Phase A queue signal on internal fence",
                                             internalSigHr);
            }
            // Stamp leases strictly AFTER queue->Signal succeeds.
            markSharedPipelineSubmitted(internalFenceVal);
            if (externalFence && signalValue > 0) {
                const HRESULT sigHr = queue->Signal(externalFence, signalValue);
                if (FAILED(sigHr)) {
                    return failHrOrDeviceRemoved("Phase A queue signal on CUDA fence", sigHr);
                }
            }
            return true;
        } catch (const std::exception& e) {
            if (device && FAILED(device->GetDeviceRemovedReason())) {
                return markDeviceRemoved("prepareProxyPhaseA exception",
                                         device->GetDeviceRemovedReason());
            }
            return fail(e.what());
        } catch (...) {
            return fail("Unhandled unknown exception during prepareProxyPhaseA");
        }
    }

    bool evaluateGpuShared(ID3D12Resource* sharedHostInput, ID3D12Resource* sharedHostOutput,
                           const Feature18Settings& settings, const NeuralPostOptions& postOpts,
                           bool resetHistory, ID3D12Fence* externalFence, std::uint64_t waitValue,
                           std::uint64_t signalValue, bool syncCpu, const float* motionTopLeft,
                           const float* motionConfidenceTopLeft, RuntimeTimings* timings,
                           const GpuSparseNvofInput* sparseNvof,
                           const GpuTemporalInput* gpuTemporal, const GpuFrameCacheKey* cacheKey,
                           bool proxyAlreadyPrepared, const GpuLaminarInput* laminarInput) {
        try {
            auto* gpuPipeline = sharedPipeline();
            if (!gpuPipeline) return fail("Shared NeuralGpuPipeline unavailable");
            if (device) {
                const HRESULT removedReason = device->GetDeviceRemovedReason();
                if (FAILED(removedReason)) {
                    return markDeviceRemoved("evaluateGpuShared pre-check", removedReason);
                }
            }
            using Clock = std::chrono::steady_clock;
            const auto prepStart = Clock::now();
            const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
            const bool hasMotion = (motionTopLeft != nullptr);
            const bool hasConfidence = (hasMotion && motionConfidenceTopLeft != nullptr);
            const bool effectiveReset = resetHistory || needsNgxReset;

            // CPU pass cache is invalidated; compute GPU pass-suffix cache start pass
            cacheValid = false;
            cachedPassCount = 0;
            const int startPass = computeGpuStartPassIndex(cacheKey, settings, effectiveReset);
            // When startPass > 0 (partial Pass-Suffix Cache hit on paused Pass 2/3 tweak),
            // gpuCacheKey already matched frame/flow/encoding; skip Laminar so resident motion.Get()
            // is preserved instead of overwritten with zeros.
            const bool useLaminar =
                (laminarInput != nullptr && laminarInput->enabled && startPass == 0);

            if (startPass == 0 && hasMotion && !(sparseNvof && sparseNvof->fwdSparse) &&
                !useLaminar) {
                if (!ensureMotionUploadBuffers(hasConfidence)) return false;
                std::memcpy(mappedMotionBuf, motionTopLeft, pixelCount * 2 * sizeof(float));
                if (hasConfidence) {
                    std::memcpy(mappedConfBuf, motionConfidenceTopLeft, pixelCount * sizeof(float));
                }
            }

            ID3D12Resource* lamMotion12 = nullptr;
            bool externalFenceAlreadyWaited = false;
            bool effectiveProxyPrepared = proxyAlreadyPrepared;

            if (useLaminar) {
                if (!waitForQueue()) return false;
                if (session->lastLaminarOwner != nullptr &&
                    (session->lastLaminarW != targetWidth ||
                     session->lastLaminarH != targetHeight)) {
                    waitSharedFenceBoundedCpu();
                }

                auto& laminarFlow = session->ensureLaminarFlow();
                const bool laminarOwnerSwitched = (session->lastLaminarOwner != this);
                if (laminarOwnerSwitched) {
                    laminarFlow.reset();
                }

                HRESULT hr = allocatorPhaseA->Reset();
                if (SUCCEEDED(hr)) {
                    hr = commandListPhaseA->Reset(allocatorPhaseA.Get(), nullptr);
                }
                if (FAILED(hr)) {
                    return failHrOrDeviceRemoved("Reset Laminar Phase A command list", hr);
                }
                OpenCommandListGuard listGuardA;
                listGuardA.arm(commandListPhaseA.Get());

                ID3D12Resource* lamCurr12 = nullptr;
                if (!laminarFlow.prepareSharedInputs(targetWidth, targetHeight, &lamCurr12)) {
                    if (laminarFlow.isDeviceRemoved() ||
                        (device && FAILED(device->GetDeviceRemovedReason()))) {
                        const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
                        writeDiagnosticLog("LaminarFlow::prepareSharedInputs device removal: " +
                                           laminarFlow.lastError());
                        return markDeviceRemoved("LaminarFlow::prepareSharedInputs",
                                                 FAILED(reason) ? reason
                                                                : DXGI_ERROR_DEVICE_REMOVED);
                    }
                    return fail("LaminarFlow::prepareSharedInputs failed: " +
                                laminarFlow.lastError());
                }
                session->lastLaminarW = targetWidth;
                session->lastLaminarH = targetHeight;

                const bool scaled = (targetWidth != width || targetHeight != height);
                auto proxyToUav = transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                commandListPhaseA->ResourceBarrier(1, &proxyToUav);
                gpuPipeline->recordEncodeHostToProxy(commandListPhaseA.Get(), sharedHostInput,
                                                     proxyFull.Get(), nullptr, width, height,
                                                     settings, postOpts);
                if (scaled) {
                    D3D12_RESOURCE_BARRIER toDs[2]{
                        transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                        transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_COMMON,
                                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                    };
                    commandListPhaseA->ResourceBarrier(2, toDs);
                    gpuPipeline->recordDownsampleColor(commandListPhaseA.Get(), proxyFull.Get(),
                                                       input.Get(), width, height, targetWidth,
                                                       targetHeight);
                    D3D12_RESOURCE_BARRIER toCopy[3]{
                        transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE),
                        transitionBarrier(proxyFull.Get(),
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                          D3D12_RESOURCE_STATE_COMMON),
                        transitionBarrier(lamCurr12, D3D12_RESOURCE_STATE_COMMON,
                                          D3D12_RESOURCE_STATE_COPY_DEST),
                    };
                    commandListPhaseA->ResourceBarrier(3, toCopy);
                    commandListPhaseA->CopyResource(lamCurr12, input.Get());
                    D3D12_RESOURCE_BARRIER backCommon[2]{
                        transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                          D3D12_RESOURCE_STATE_COMMON),
                        transitionBarrier(lamCurr12, D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_STATE_COMMON),
                    };
                    commandListPhaseA->ResourceBarrier(2, backCommon);
                } else {
                    D3D12_RESOURCE_BARRIER toCopy[2]{
                        transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE),
                        transitionBarrier(lamCurr12, D3D12_RESOURCE_STATE_COMMON,
                                          D3D12_RESOURCE_STATE_COPY_DEST),
                    };
                    commandListPhaseA->ResourceBarrier(2, toCopy);
                    commandListPhaseA->CopyResource(lamCurr12, proxyFull.Get());
                    D3D12_RESOURCE_BARRIER backCommon[2]{
                        transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                          D3D12_RESOURCE_STATE_COMMON),
                        transitionBarrier(lamCurr12, D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_STATE_COMMON),
                    };
                    commandListPhaseA->ResourceBarrier(2, backCommon);
                }

                listGuardA.disarm();
                hr = commandListPhaseA->Close();
                if (FAILED(hr)) {
                    return failHrOrDeviceRemoved("Close Laminar Phase A command list", hr);
                }

                if (!waitForSharedPipelineOrder()) {
                    return false;
                }
                if (externalFence && waitValue > 0) {
                    const HRESULT waitHr = queue->Wait(externalFence, waitValue);
                    if (FAILED(waitHr)) {
                        return failHrOrDeviceRemoved("Laminar Phase A wait on CUDA fence", waitHr);
                    }
                    externalFenceAlreadyWaited = true;
                }
                ID3D12CommandList* listsA[]{commandListPhaseA.Get()};
                queue->ExecuteCommandLists(1, listsA);
                const std::uint64_t internalFenceVal = ++fenceValue;
                const HRESULT internalSigHr = queue->Signal(fence.Get(), internalFenceVal);
                if (FAILED(internalSigHr)) {
                    return failHrOrDeviceRemoved("Laminar Phase A queue signal on internal fence",
                                                 internalSigHr);
                }
                markSharedPipelineSubmitted(internalFenceVal);

                if (!laminarFlow.executeShared(
                        queue.Get(), targetWidth, targetHeight, laminarInput->useCpmLk,
                        laminarInput->quality,
                        laminarInput->forceReset || effectiveReset || laminarOwnerSwitched,
                        &lamMotion12)) {
                    session->lastLaminarOwner = nullptr;
                    if (laminarFlow.isDeviceRemoved() ||
                        (device && FAILED(device->GetDeviceRemovedReason()))) {
                        const HRESULT reason = device ? device->GetDeviceRemovedReason() : S_OK;
                        writeDiagnosticLog("LaminarFlow::executeShared device removal: " +
                                           laminarFlow.lastError());
                        return markDeviceRemoved("LaminarFlow::executeShared",
                                                 FAILED(reason) ? reason
                                                                : DXGI_ERROR_DEVICE_REMOVED);
                    }
                    return fail("LaminarFlow::executeShared failed: " + laminarFlow.lastError());
                }
                session->lastLaminarOwner = this;
                effectiveProxyPrepared = true;
            } else if (!proxyAlreadyPrepared) {
                // Wait on previous frame's command allocator before resetting (Phase A already waited if run)
                if (!waitForQueue()) return false;
            }

            OpenCommandListGuard listGuard;
            if (!resetCommandList(listGuard)) return false;

            if (!recordPipeline(sharedHostInput, sharedHostOutput, settings, postOpts,
                                effectiveReset, hasMotion, hasConfidence, startPass, false,
                                sparseNvof, gpuTemporal, effectiveProxyPrepared, lamMotion12,
                                cacheKey)) {
                return false;
            }

            listGuard.disarm();
            const HRESULT closeHr = commandList->Close();
            if (FAILED(closeHr)) {
                return failHrOrDeviceRemoved("Close GPU shared command list", closeHr);
            }

            const auto submitStart = Clock::now();
            if (timings) {
                timings->prepareMs =
                    std::chrono::duration<double, std::milli>(submitStart - prepStart).count();
                timings->passCacheHit = (startPass >= passCount);
                timings->passesExecuted = std::max(0, passCount - startPass);
            }

            if (!waitForSharedPipelineOrder()) {
                return false;
            }
            if (externalFence && waitValue > 0 && !externalFenceAlreadyWaited) {
                const HRESULT waitHr = queue->Wait(externalFence, waitValue);
                if (FAILED(waitHr)) {
                    return failHrOrDeviceRemoved("Queue wait on CUDA shared fence", waitHr);
                }
            }

            ID3D12CommandList* lists[]{commandList.Get()};
            queue->ExecuteCommandLists(1, lists);

            const std::uint64_t internalFenceVal = ++fenceValue;
            const HRESULT internalSigHr = queue->Signal(fence.Get(), internalFenceVal);
            if (FAILED(internalSigHr)) {
                return failHrOrDeviceRemoved("Signal internal D3D12 fence", internalSigHr);
            }
            // Stamp all runtime, shared pipeline, and TemporalGpu leases strictly AFTER queue->Signal succeeds.
            markSharedPipelineSubmitted(internalFenceVal);
            if (gpuTemporal && gpuTemporal->enabled && gpuTemporal->markSubmittedCallback) {
                gpuTemporal->markSubmittedCallback(fence.Get(), internalFenceVal);
            }
            if (startPass < passCount) {
                needsNgxReset = false;
            }

            if (externalFence && signalValue > 0) {
                const HRESULT sigHr = queue->Signal(externalFence, signalValue);
                if (FAILED(sigHr)) {
                    return failHrOrDeviceRemoved("Queue signal on CUDA shared fence", sigHr);
                }
            }

            if (syncCpu) {
                if (!waitForFenceValue(internalFenceVal)) return false;
            }

            commitGpuPassCache(cacheKey, settings);

            if (timings) {
                timings->submitWaitMs =
                    std::chrono::duration<double, std::milli>(Clock::now() - submitStart).count();
            }
            ++evaluateCount;
            return true;
        } catch (const std::exception& e) {
            if (device && FAILED(device->GetDeviceRemovedReason())) {
                return markDeviceRemoved("evaluateGpuShared exception",
                                         device->GetDeviceRemovedReason());
            }
            return fail(e.what());
        } catch (...) {
            return fail("Unhandled unknown exception during evaluateGpuShared");
        }
    }

    bool ensureSession(int reqWidth, int reqHeight, const Feature18Settings& settings,
                       bool resetHistory, bool& configurationChanged) {
        const auto [reqTW, reqTH] =
            computeInferenceExtent(reqWidth, reqHeight, settings.inferenceScalePercent);
        configurationChanged = width != reqWidth || height != reqHeight || targetWidth != reqTW ||
                               targetHeight != reqTH || modelPreset != settings.modelPreset ||
                               passCount != settings.passCount;
        if (configurationChanged) {
            needsNgxReset = true;
        }
        if (configurationChanged && initialized) {
            const bool devRemoved = deviceRemoved.load(std::memory_order_acquire) ||
                                    (device && FAILED(device->GetDeviceRemovedReason()));
            if (devRemoved) {
                shutdown();
            } else {
                releaseFeatureResources(false);
            }
        }
        if (resetHistory && failureLatched) {
            const bool devRemoved = deviceRemoved.load(std::memory_order_acquire) ||
                                    (device && FAILED(device->GetDeviceRemovedReason()));
            if (devRemoved) {
                shutdown();
            } else {
                // Preserve live ID3D12Device & SharedDeviceSession so bridge resources remain valid.
                releaseFeatureResources(false);
            }
            failureLatched = false;
            deviceRemoved.store(false, std::memory_order_release);
            syncSnapshot();
        }
        if (failureLatched) {
            return false;
        }
        if (!initialized && !initialize(reqWidth, reqHeight, settings)) {
            failureLatched = true;
            syncSnapshot();
            return false;
        }
        return true;
    }
};

void writeDiagnosticLog(const std::string& message) noexcept {
    try {
        SYSTEMTIME time{};
        GetLocalTime(&time);
        char prefix[96]{};
        std::snprintf(prefix, sizeof(prefix), "%04u-%02u-%02u %02u:%02u:%02u.%03u ", time.wYear,
                      time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond,
                      time.wMilliseconds);
        const std::string line = std::string(prefix) + message + "\n";
        OutputDebugStringA(("ResolveDlss5: " + line).c_str());

        std::scoped_lock lock(g_logMutex);
        static HANDLE logHandle = INVALID_HANDLE_VALUE;
        static std::wstring logPath;
        if (logPath.empty()) {
            std::filesystem::path directory = applicationDataDirectory().parent_path();
            std::error_code ignored;
            std::filesystem::create_directories(directory, ignored);
            logPath = (directory / L"ResolveDlss5.log").wstring();
        }
        if (logHandle == INVALID_HANDLE_VALUE) {
            logHandle = CreateFileW(logPath.c_str(), FILE_APPEND_DATA,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        if (logHandle != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            if (!WriteFile(logHandle, line.data(), static_cast<DWORD>(line.size()), &written,
                           nullptr)) {
                CloseHandle(logHandle);
                logHandle = INVALID_HANDLE_VALUE;
            }
        }
    } catch (...) {
        OutputDebugStringA("ResolveDlss5: diagnostic logging failed\n");
    }
}

Feature18Runtime::Feature18Runtime() : impl_(std::make_unique<Impl>()) {
    writeDiagnosticLog("Feature18Runtime instance created");
}

Feature18Runtime::~Feature18Runtime() {
    if (!impl_) {
        return;
    }
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    impl_->shutdown();
    writeDiagnosticLog("Feature18Runtime instance destroyed");
}

bool Feature18Runtime::process(const float* source, int sourceRowBytes, float* destination,
                               int destinationRowBytes, int width, int height,
                               const Feature18Settings& settings, bool resetHistory,
                               bool returnNeuralProxy, const float* motionTopLeft,
                               RuntimeTimings* timings, const NeuralPostOptions* postOptions,
                               const float* motionConfidenceTopLeft) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    if (timings) *timings = {};
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    const auto locked = Clock::now();
    if (timings)
        timings->lockMs = std::chrono::duration<double, std::milli>(locked - start).count();
    if (!source || !destination || width <= 0 || height <= 0 || width > 16384 || height > 16384 ||
        std::abs(static_cast<std::int64_t>(sourceRowBytes)) <
            static_cast<std::int64_t>(width) * 16 ||
        std::abs(static_cast<std::int64_t>(destinationRowBytes)) <
            static_cast<std::int64_t>(width) * 16 ||
        !validColorSettings(settings) || settings.passCount < 1 || settings.passCount > 3) {
        return impl_->fail(
            "Invalid frame/stride, pass count or color settings. HDR peak must be 100-10000 nits "
            "and at least reference white.");
    }

    bool configurationChanged = false;
    if (!impl_->ensureSession(width, height, settings, resetHistory, configurationChanged)) {
        return false;
    }
    if (timings)
        timings->initializeMs =
            std::chrono::duration<double, std::milli>(Clock::now() - locked).count();

    const NeuralPostOptions opts = postOptions ? *postOptions : NeuralPostOptions{};
    if (!impl_->evaluateCpu(source, sourceRowBytes, destination, destinationRowBytes, settings, opts,
                            resetHistory || configurationChanged, returnNeuralProxy, motionTopLeft,
                            motionConfidenceTopLeft, timings)) {
        impl_->failureLatched = true;
        impl_->syncSnapshot();
        return false;
    }
    impl_->lastError.clear();
    impl_->syncSnapshot();
    if (timings)
        timings->totalMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return true;
}

bool Feature18Runtime::canHitGpuPassCache(const GpuFrameCacheKey& key,
                                          const Feature18Settings& settings,
                                          bool resetHistory) const noexcept {
    if (!key.valid || resetHistory || !impl_ ||
        impl_->deviceRemoved.load(std::memory_order_acquire)) {
        return false;
    }
    std::scoped_lock lock(impl_->mutex);
    if (!impl_->initialized || impl_->failureLatched || impl_->needsNgxReset) {
        return false;
    }
    const auto [reqTW, reqTH] =
        computeInferenceExtent(key.width, key.height, settings.inferenceScalePercent);
    if (impl_->width != key.width || impl_->height != key.height || impl_->targetWidth != reqTW ||
        impl_->targetHeight != reqTH || impl_->modelPreset != settings.modelPreset ||
        impl_->passCount != settings.passCount) {
        return false;
    }
    return impl_->computeGpuStartPassIndex(&key, settings, resetHistory) >= impl_->passCount;
}

bool Feature18Runtime::prepareGpuProxyPhaseA(ID3D12Resource* sharedHostInput,
                                             ID3D12Resource* sharedRefInput,
                                             ID3D12Resource* outCurrProxyRgba8,
                                             ID3D12Resource* outPrevProxyRgba8, int width,
                                             int height, const Feature18Settings& settings,
                                             const NeuralPostOptions& postOptions,
                                             ID3D12Fence* externalFence, std::uint64_t waitValue,
                                             std::uint64_t signalValue, bool resetHistory) {
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    if (!sharedHostInput || !outCurrProxyRgba8 || width <= 0 || height <= 0 || width > 16384 ||
        height > 16384 || !validColorSettings(settings) || settings.passCount < 1 ||
        settings.passCount > 3) {
        return impl_->fail("Invalid Phase A GPU proxy arguments");
    }
    bool configurationChanged = false;
    if (!impl_->ensureSession(width, height, settings, resetHistory, configurationChanged)) {
        return false;
    }
    ID3D12Device* expectedDev = impl_->device.Get();
    if (!belongsToDevice(sharedHostInput, expectedDev) ||
        !belongsToDevice(sharedRefInput, expectedDev) ||
        !belongsToDevice(outCurrProxyRgba8, expectedDev) ||
        !belongsToDevice(outPrevProxyRgba8, expectedDev) ||
        !belongsToDevice(externalFence, expectedDev)) {
        return impl_->fail("Cross-device D3D12 resource or fence mismatch in Phase A");
    }
    if (!impl_->prepareProxyPhaseA(sharedHostInput, sharedRefInput, outCurrProxyRgba8,
                                   outPrevProxyRgba8, settings, postOptions, externalFence,
                                   waitValue, signalValue)) {
        impl_->failureLatched = true;
        impl_->syncSnapshot();
        return false;
    }
    return true;
}

bool Feature18Runtime::processGpuBuffers(ID3D12Resource* sharedHostInput,
                                         ID3D12Resource* sharedHostOutput, int width, int height,
                                         const Feature18Settings& settings, bool resetHistory,
                                         const NeuralPostOptions& postOptions,
                                         ID3D12Fence* externalFence, std::uint64_t waitValue,
                                         std::uint64_t signalValue, bool syncCpu,
                                         const float* motionTopLeft,
                                         const float* motionConfidenceTopLeft,
                                         RuntimeTimings* timings,
                                         const GpuSparseNvofInput* sparseNvof,
                                         const GpuTemporalInput* gpuTemporal,
                                         const GpuFrameCacheKey* cacheKey,
                                         bool proxyAlreadyPrepared,
                                         const GpuLaminarInput* laminarInput) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    if (timings) *timings = {};
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    const auto locked = Clock::now();
    if (timings)
        timings->lockMs = std::chrono::duration<double, std::milli>(locked - start).count();
    if (!sharedHostInput || !sharedHostOutput || width <= 0 || height <= 0 || width > 16384 ||
        height > 16384 || !validColorSettings(settings) || settings.passCount < 1 ||
        settings.passCount > 3) {
        return impl_->fail("Invalid shared GPU buffers or settings");
    }

    bool configurationChanged = false;
    if (!impl_->ensureSession(width, height, settings, resetHistory, configurationChanged)) {
        return false;
    }
    ID3D12Device* expectedDev = impl_->device.Get();
    if (!belongsToDevice(sharedHostInput, expectedDev) ||
        !belongsToDevice(sharedHostOutput, expectedDev) ||
        !belongsToDevice(externalFence, expectedDev) ||
        (sparseNvof && (!belongsToDevice(sparseNvof->fwdSparse, expectedDev) ||
                        !belongsToDevice(sparseNvof->bwdSparse, expectedDev) ||
                        !belongsToDevice(sparseNvof->fwdCost, expectedDev) ||
                        !belongsToDevice(sparseNvof->bwdCost, expectedDev)))) {
        return impl_->fail("Cross-device D3D12 resource or fence mismatch in processGpuBuffers");
    }
    if (timings)
        timings->initializeMs =
            std::chrono::duration<double, std::milli>(Clock::now() - locked).count();

    if (!impl_->evaluateGpuShared(sharedHostInput, sharedHostOutput, settings, postOptions,
                                  resetHistory || configurationChanged, externalFence, waitValue,
                                  signalValue, syncCpu, motionTopLeft, motionConfidenceTopLeft,
                                  timings, sparseNvof, gpuTemporal, cacheKey,
                                  proxyAlreadyPrepared, laminarInput)) {
        impl_->failureLatched = true;
        impl_->syncSnapshot();
        return false;
    }
    impl_->lastError.clear();
    impl_->syncSnapshot();
    if (timings)
        timings->totalMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return true;
}

std::string Feature18Runtime::lastError() const {
    std::scoped_lock lock(impl_->snapshotMutex);
    return impl_->snapLastError;
}
bool Feature18Runtime::isDeviceRemoved() const noexcept {
    if (!impl_) return false;
    if (impl_->deviceRemoved.load(std::memory_order_acquire)) return true;
    ComPtr<ID3D12Device> dev;
    {
        std::scoped_lock lock(impl_->snapshotMutex);
        dev = impl_->snapDevice;
    }
    return dev && FAILED(dev->GetDeviceRemovedReason());
}
bool Feature18Runtime::ensureDevice() {
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    if (impl_->device) {
        const HRESULT reason = impl_->device->GetDeviceRemovedReason();
        if (SUCCEEDED(reason)) return true;
        return impl_->markDeviceRemoved("Feature18Runtime::ensureDevice", reason);
    }
    return impl_->chooseDevice();
}
ID3D12Device* Feature18Runtime::deviceForPostprocessing() const noexcept {
    std::scoped_lock lock(impl_->snapshotMutex);
    return impl_->snapDevice.Get();
}
std::shared_ptr<GpuResourcePool> Feature18Runtime::resourcePool() const noexcept {
    std::scoped_lock lock(impl_->snapshotMutex);
    return impl_->snapPool;
}
ID3D12CommandQueue* Feature18Runtime::commandQueue() const noexcept {
    std::scoped_lock lock(impl_->snapshotMutex);
    return impl_->snapQueue;
}
LUID Feature18Runtime::adapterLuid() const noexcept {
    std::scoped_lock lock(impl_->snapshotMutex);
    return impl_->snapAdapterLuid;
}

std::string Feature18Runtime::snippetVersion() const {
    {
        std::scoped_lock lock(impl_->snapshotMutex);
        if (!impl_->snapSnippetVersion.empty()) {
            return impl_->snapSnippetVersion;
        }
    }
    static std::mutex cachedVerMutex;
    static std::string cachedDiskVersion;
    {
        std::scoped_lock lock(cachedVerMutex);
        if (!cachedDiskVersion.empty()) {
            return cachedDiskVersion;
        }
        const auto dllPath = resolveSnippetDllPath();
        if (std::filesystem::exists(dllPath)) {
            cachedDiskVersion = queryFileVersionString(dllPath.wstring());
            return cachedDiskVersion;
        }
    }
    return "not found";
}

std::string Feature18Runtime::runtimeStatus(bool cudaBridgeActive) const {
    bool latched = false;
    bool init = false;
    std::string err;
    std::string ver;
    {
        std::scoped_lock lock(impl_->snapshotMutex);
        latched = impl_->snapFailureLatched;
        init = impl_->snapInitialized;
        err = impl_->snapLastError;
        ver = impl_->snapSnippetVersion;
    }
    if (latched && !err.empty()) {
        return "Error: " + err;
    }
    if (ver.empty()) {
        ver = snippetVersion();
    }
    const std::string backend = cudaBridgeActive ? "CUDA-D3D12 GPU" : "D3D12 GPU";
    if (init) {
        return "Ready · DLSSNR " + ver + " · " + backend;
    }
    return "Standby · DLSSNR " + ver + " · " + backend;
}

void Feature18Runtime::releaseIdleResources() {
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    const bool devRemoved = impl_->deviceRemoved.load(std::memory_order_acquire) ||
                            (impl_->device && FAILED(impl_->device->GetDeviceRemovedReason()));
    impl_->releaseFeatureResources(devRemoved);
    if (impl_->session && impl_->session->pool) {
        impl_->session->pool->trimCompleted();
    }
    impl_->syncSnapshot();
}

void Feature18Runtime::reset() {
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    impl_->shutdown();
    impl_->failureLatched = false;
    impl_->deviceRemoved.store(false, std::memory_order_release);
    impl_->lastError.clear();
    impl_->syncSnapshot();
}

}  // namespace resolve_dlss5
