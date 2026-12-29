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
    bool coreInitialized = false, snippetInitialized = false;
    HMODULE module = nullptr;
    void** hook = nullptr;
    std::string snippetVersion;
    SnippetInitExtFn init = nullptr;
    CreateFeatureFn create = nullptr;
    EvaluateFeatureFn evaluate = nullptr;
    ReleaseFeatureFn release = nullptr;
    ShutdownFn shutdown = nullptr;
    ~SharedDeviceSession() {
        DWORD seh = 0;
        if (snippetInitialized && shutdown) callShutdownSafely(shutdown, device.Get(), &seh);
        const bool restored = restoreSnippetCallerCompatibility(hook);
        if (module && restored) FreeLibrary(module);
        if (coreInitialized)
            callShutdownSafely(static_cast<ShutdownFn>(&NVSDK_NGX_D3D12_Shutdown1), device.Get(),
                               &seh);
        writeDiagnosticLog("Last shared device/session consumer released");
    }
};
std::weak_ptr<SharedDeviceSession> g_deviceSession;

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
    std::mutex mutex;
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
    std::unique_ptr<NeuralGpuPipeline> gpuPipeline;
    LaminarFlow laminarFlow;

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

    bool ensureGpuTemporalScratch() {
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

    bool fail(const std::string& message) {
        lastError = message;
        writeDiagnosticLog("ERROR: " + message);
        return false;
    }

    bool failHr(const char* operation, HRESULT result) {
        char message[192]{};
        std::snprintf(message, sizeof(message), "%s failed (HRESULT 0x%08X)", operation,
                      static_cast<unsigned int>(result));
        return fail(message);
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

    bool waitForQueue() {
        if (!queue || !fence) return true;
        const std::uint64_t value = ++fenceValue;
        HRESULT result = queue->Signal(fence.Get(), value);
        if (FAILED(result)) {
            return failHr("Signal D3D12 fence", result);
        }
        if (fence->GetCompletedValue() >= value) {
            return true;
        }
        ResetEvent(fenceEvent);
        result = fence->SetEventOnCompletion(value, fenceEvent);
        if (FAILED(result)) {
            return failHr("Set D3D12 fence event", result);
        }
        const DWORD waitResult = WaitForSingleObject(fenceEvent, kFenceTimeoutMs);
        if (waitResult == WAIT_OBJECT_0) {
            return true;
        }
        const HRESULT removedReason = device ? device->GetDeviceRemovedReason() : S_OK;
        char msg[256]{};
        std::snprintf(msg, sizeof(msg),
                      "Bounded D3D12 fence wait failed (wait=%lu, deviceRemoved=0x%08X)",
                      static_cast<unsigned long>(waitResult),
                      static_cast<unsigned int>(removedReason));
        invalidatePassCache();
        return fail(msg);
    }

    bool executeAndWait() {
        const HRESULT result = commandList->Close();
        if (FAILED(result)) {
            return failHr("Close D3D12 command list", result);
        }
        ID3D12CommandList* lists[]{commandList.Get()};
        const std::uint64_t targetFence = fenceValue + 1;
        for (auto& lease : leases) lease.submitted(fence.Get(), targetFence);
        if (gpuPipeline) gpuPipeline->markSubmitted(fence.Get(), targetFence);
        queue->ExecuteCommandLists(1, lists);
        return waitForQueue();
    }

    bool resetCommandList() {
        HRESULT result = allocator->Reset();
        if (SUCCEEDED(result)) {
            result = commandList->Reset(allocator.Get(), nullptr);
        }
        return SUCCEEDED(result) || failHr("Reset D3D12 command list", result);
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
            device = session->device;
            writeDiagnosticLog("Reused shared D3D12 device/session");
            return true;
        }
        session = std::make_shared<SharedDeviceSession>();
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
                char adapterName[256]{};
                WideCharToMultiByte(CP_UTF8, 0, description.Description, -1, adapterName,
                                    static_cast<int>(sizeof(adapterName)), nullptr, nullptr);
                writeDiagnosticLog(std::string("D3D12 adapter selected: ") + adapterName);
                session->device = device;
                session->adapterLuid = description.AdapterLuid;
                session->pool = std::make_shared<GpuResourcePool>(
                    device.Get(), 2048ULL * 1024ULL * 1024ULL);
                g_deviceSession = session;
                return true;
            }
        }
        return fail("No compatible NVIDIA D3D12 adapter was found");
    }

    bool createD3DObjects() {
        if (!chooseDevice()) {
            return false;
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
            return failHr("Create D3D12 command objects", result);
        }
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent) return fail("Create D3D12 fence event failed");
        try {
            gpuPipeline = std::make_unique<NeuralGpuPipeline>(device.Get(), session->pool);
        } catch (const std::exception& e) {
            return fail(std::string("Create NeuralGpuPipeline failed: ") + e.what());
        }
        laminarFlow.setSharedDevice(device.Get(), session->adapterLuid);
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
        if (!createTexture(targetWidth, targetHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                           output) ||
            !createTexture(targetWidth, targetHeight, DXGI_FORMAT_R16G16_FLOAT,
                           D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                           motion) ||
            !createTexture(targetWidth, targetHeight, DXGI_FORMAT_R32_FLOAT,
                           D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, depth)) {
            return false;
        }

        const UINT64 hostBytes = static_cast<UINT64>(width) * height * 16ULL;
        const UINT64 motionBytes = static_cast<UINT64>(width) * height * 8ULL;
        const UINT64 confBytes = static_cast<UINT64>(width) * height * 4ULL;
        if (!createBuffer(hostBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                          hostInputUpload) ||
            !createBuffer(hostBytes, D3D12_HEAP_TYPE_DEFAULT,
                          D3D12_RESOURCE_STATE_UNORDERED_ACCESS, hostOutputDefault, true) ||
            !createBuffer(hostBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                          hostOutputReadback) ||
            !createBuffer(motionBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                          motionBufUpload) ||
            !createBuffer(confBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
                          confBufUpload)) {
            return false;
        }

        const D3D12_RANGE noRead{0, 0};
        void* mapped = nullptr;
        if (FAILED(hostInputUpload->Map(0, &noRead, &mapped)) || !mapped)
            return fail("Map hostInputUpload failed");
        mappedHostInput = static_cast<float*>(mapped);

        mapped = nullptr;
        if (FAILED(motionBufUpload->Map(0, &noRead, &mapped)) || !mapped)
            return fail("Map motionBufUpload failed");
        mappedMotionBuf = static_cast<float*>(mapped);

        mapped = nullptr;
        if (FAILED(confBufUpload->Map(0, &noRead, &mapped)) || !mapped)
            return fail("Map confBufUpload failed");
        mappedConfBuf = static_cast<float*>(mapped);

        // Readback buffer for returnNeuralProxy (legacy smoke/contract tests)
        const auto outDesc = output->GetDesc();
        UINT64 total = 0;
        device->GetCopyableFootprints(&outDesc, 0, 1, 0, &proxyReadbackFootprint, nullptr, nullptr,
                                      &total);
        return createBuffer(total, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST,
                            proxyReadback);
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
            writeDiagnosticLog("NGX Core Init succeeded");

            snippetModule =
                LoadLibraryExW(dllPath.c_str(), nullptr,
                               LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (!snippetModule) {
                return fail("Load private nvngx_dlssnr.dll failed: " + dllPath.string());
            }
            session->module = snippetModule;
            session->snippetVersion = dllVersion;
            writeDiagnosticLog("Private DLSSNR runtime loaded: " + dllPath.string() + " (v" +
                               dllVersion + ")");
            snippetInit = getExport<SnippetInitExtFn>(snippetModule, "NVSDK_NGX_D3D12_Init_Ext");
            snippetCreate =
                getExport<CreateFeatureFn>(snippetModule, "NVSDK_NGX_D3D12_CreateFeature");
            snippetEvaluate =
                getExport<EvaluateFeatureFn>(snippetModule, "NVSDK_NGX_D3D12_EvaluateFeature");
            snippetRelease =
                getExport<ReleaseFeatureFn>(snippetModule, "NVSDK_NGX_D3D12_ReleaseFeature");
            snippetShutdown = getExport<ShutdownFn>(snippetModule, "NVSDK_NGX_D3D12_Shutdown1");
            if (!snippetInit || !snippetCreate || !snippetEvaluate || !snippetRelease ||
                !snippetShutdown) {
                return fail("Private DLSSNR runtime exports are incomplete");
            }
            if (!installSnippetCallerCompatibility(snippetModule, &snippetIatSlot)) {
                return fail("Install DLSSNR caller compatibility hook failed");
            }
            session->hook = snippetIatSlot;
            ngxResult =
                callSnippetInitSafely(snippetInit, dataDirectory.c_str(), device.Get(), &sehCode);
            if (sehCode || !ngxSucceeded(ngxResult)) {
                return failNgx("DLSSNR Init_Ext", ngxResult, sehCode);
            }
            session->snippetInitialized = true;
            session->init = snippetInit;
            session->create = snippetCreate;
            session->evaluate = snippetEvaluate;
            session->release = snippetRelease;
            session->shutdown = snippetShutdown;
            writeDiagnosticLog("DLSSNR Init_Ext succeeded (version=" + dllVersion + ")");
        } else {
            snippetModule = session->module;
            snippetInit = session->init;
            snippetCreate = session->create;
            snippetEvaluate = session->evaluate;
            snippetRelease = session->release;
            snippetShutdown = session->shutdown;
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
        if (!executeAndWait()) return false;

        auto* zeroMotionUpload = zeroMotion.Get();
        auto* depthUpload = zeroDepth.Get();
        zeroMotion.Reset();
        zeroDepth.Reset();
        std::erase_if(leases, [=](const GpuResourcePool::Lease& lease) {
            return lease.get() == zeroMotionUpload || lease.get() == depthUpload;
        });
        writeDiagnosticLog("Feature 18 CreateFeature succeeded (" + std::to_string(targetWidth) +
                           "x" + std::to_string(targetHeight) +
                           ", modelPreset=" + std::to_string(static_cast<int>(modelPreset)) + ")");
        return true;
    }

    bool initialize(int requestedWidth, int requestedHeight, const Feature18Settings& requested) {
        const auto [tw, th] =
            computeInferenceExtent(requestedWidth, requestedHeight, requested.inferenceScalePercent);
        width = requestedWidth;
        height = requestedHeight;
        targetWidth = tw;
        targetHeight = th;
        modelPreset = requested.modelPreset;
        passCount = requested.passCount;
        lastError.clear();
        invalidatePassCache();

        writeDiagnosticLog("Initialize requested: source=" + std::to_string(width) + "x" +
                           std::to_string(height) + ", target=" + std::to_string(targetWidth) +
                           "x" + std::to_string(targetHeight) +
                           ", modelPreset=" + std::to_string(static_cast<int>(modelPreset)) +
                           ", passes=" + std::to_string(passCount));

        if (!createD3DObjects() || !createFrameResources() || !initializeNgx()) {
            const std::string savedError = lastError;
            shutdown();
            lastError = savedError;
            failureLatched = true;
            return false;
        }

        if (passCount > 1) {
            if (!resetCommandList()) return false;
            for (int i = 0; i < passCount - 1; ++i) {
                auto& p = passes[static_cast<std::size_t>(i)];
                DWORD seh = 0;
                if (!createTexture(targetWidth, targetHeight, DXGI_FORMAT_R8G8B8A8_UNORM,
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                   D3D12_RESOURCE_STATE_COMMON, p.output))
                    return false;
                auto result = callAllocateParametersSafely(&p.parameters, &seh);
                if (seh || !ngxSucceeded(result) || !p.parameters)
                    return failNgx("Allocate extra pass parameters", result, seh);
                if (!setCreateParametersSafely(p.parameters, static_cast<unsigned>(targetWidth),
                                               static_cast<unsigned>(targetHeight),
                                               static_cast<int>(modelPreset), &seh))
                    return failNgx("Configure extra pass", NVSDK_NGX_Result_FAIL_PlatformError,
                                   seh);
                result = callCreateFeatureSafely(snippetCreate, commandList.Get(), p.parameters,
                                                 &p.feature, &seh);
                if (seh || !ngxSucceeded(result) || !p.feature)
                    return failNgx("Create extra NR pass", result, seh);
            }
            if (!executeAndWait()) return false;
        }
        initialized = true;
        failureLatched = false;
        lastError.clear();
        writeDiagnosticLog("Feature 18 D3D12 session initialized");
        return true;
    }

    void shutdown() noexcept {
        invalidatePassCache();
        if (queue && fence) {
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
        snippetModule = nullptr;
        snippetIatSlot = nullptr;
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

        laminarFlow.setSharedDevice(nullptr, {});
        gpuPipeline.reset();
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
        commandListPhaseA.Reset();
        allocatorPhaseA.Reset();
        commandList.Reset();
        allocator.Reset();
        queue.Reset();
        fence.Reset();
        device.Reset();
        leases.clear();
        session.reset();
        if (fenceEvent) {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }
        initialized = false;
        evaluateCount = 0;
        width = 0;
        height = 0;
        targetWidth = 0;
        targetHeight = 0;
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
            gpuFullMotionValid = false;
            const bool needNvofFullMotion =
                useGpuTemporal && gpuTemporal->needsMotion && useSparseNvof;
            const bool needLaminarFullMotion =
                useGpuTemporal && gpuTemporal->needsMotion && useLaminarMotion;

            if (useLaminarMotion) {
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
                    commandList->Close();
                    return failNgx("Set NR pass parameters", NVSDK_NGX_Result_FAIL_PlatformError,
                                   sehCode);
                }
                const auto result = callEvaluateFeatureSafely(snippetEvaluate, commandList.Get(),
                                                              handle, params, &sehCode);
                if (sehCode || !ngxSucceeded(result)) {
                    commandList->Close();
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

            gpuTemporal->recordCallback(
                commandList.Get(), tempCurrentBuf.Get(), tempGuideBuf.Get(),
                passFullMotionToTemporal ? gpuFullMotionBuf.Get() : nullptr, tempDeltaOutBuf.Get(),
                fence.Get(), fenceValue + 1);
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
        using Clock = std::chrono::steady_clock;
        const auto preparationStart = Clock::now();
        const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
        const std::size_t rowFloatCount = static_cast<std::size_t>(width) * 4;
        const std::size_t rowBytes = rowFloatCount * sizeof(float);
        const bool hasMotion = (motionTopLeft != nullptr);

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
            computeStartPassIndex(resetHistory, hasMotion, srcDigest, motDigest, settings);

        // Stream host float4 rows into write-combined upload buffer in parallel
        // (skip upload on full pass-cache hit? No, CompositeToHostVertical reads hostInput!)
        parallelRows(height, pixelCount, [&](int y) noexcept {
            const auto* srcRow = reinterpret_cast<const std::byte*>(source) +
                                 static_cast<std::ptrdiff_t>(y) * sourceRowBytes;
            std::memcpy(mappedHostInput + static_cast<std::size_t>(y) * rowFloatCount, srcRow,
                        rowBytes);
        });

        const bool hasConfidence = (hasMotion && motionConfidenceTopLeft != nullptr);
        if (hasMotion) {
            std::memcpy(mappedMotionBuf, motionTopLeft, pixelCount * 2 * sizeof(float));
            if (hasConfidence) {
                std::memcpy(mappedConfBuf, motionConfidenceTopLeft, pixelCount * sizeof(float));
            }
        }

        if (!resetCommandList()) return false;
        if (!recordPipeline(hostInputUpload.Get(), hostOutputDefault.Get(), settings, postOpts,
                            resetHistory, hasMotion, hasConfidence, startPass, returnNeuralProxy)) {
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

        if (!executeAndWait()) return false;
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
        // Wait on previous frame before resetting Phase A allocator
        if (!waitForQueue()) return false;
        HRESULT hr = allocatorPhaseA->Reset();
        if (SUCCEEDED(hr)) {
            hr = commandListPhaseA->Reset(allocatorPhaseA.Get(), nullptr);
        }
        if (FAILED(hr)) return failHr("Reset Phase A command list", hr);

        const bool scaled = (targetWidth != width || targetHeight != height);
        auto encodeAndPack = [&](ID3D12Resource* hostBuf, ID3D12Resource* outRgba8) {
            auto proxyToUav = transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            commandListPhaseA->ResourceBarrier(1, &proxyToUav);
            gpuPipeline->recordEncodeHostToProxy(commandListPhaseA.Get(), hostBuf, proxyFull.Get(),
                                                 nullptr, width, height, settings, postOpts);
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
                transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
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

        hr = commandListPhaseA->Close();
        if (FAILED(hr)) return failHr("Close Phase A command list", hr);

        if (externalFence && waitValue > 0) {
            const HRESULT waitHr = queue->Wait(externalFence, waitValue);
            if (FAILED(waitHr)) return failHr("Phase A queue wait on CUDA fence", waitHr);
        }
        ID3D12CommandList* lists[]{commandListPhaseA.Get()};
        const std::uint64_t internalFenceVal = fenceValue + 1;
        for (auto& lease : leases) lease.submitted(fence.Get(), internalFenceVal);
        if (gpuPipeline) gpuPipeline->markSubmitted(fence.Get(), internalFenceVal);
        queue->ExecuteCommandLists(1, lists);
        if (externalFence && signalValue > 0) {
            const HRESULT sigHr = queue->Signal(externalFence, signalValue);
            if (FAILED(sigHr)) return failHr("Phase A queue signal on CUDA fence", sigHr);
        }
        return true;
    }

    bool evaluateGpuShared(ID3D12Resource* sharedHostInput, ID3D12Resource* sharedHostOutput,
                           const Feature18Settings& settings, const NeuralPostOptions& postOpts,
                           bool resetHistory, ID3D12Fence* externalFence, std::uint64_t waitValue,
                           std::uint64_t signalValue, bool syncCpu, const float* motionTopLeft,
                           const float* motionConfidenceTopLeft, RuntimeTimings* timings,
                           const GpuSparseNvofInput* sparseNvof,
                           const GpuTemporalInput* gpuTemporal, const GpuFrameCacheKey* cacheKey,
                           bool proxyAlreadyPrepared, const GpuLaminarInput* laminarInput) {
        using Clock = std::chrono::steady_clock;
        const auto prepStart = Clock::now();
        const std::size_t pixelCount = static_cast<std::size_t>(width) * height;
        const bool hasMotion = (motionTopLeft != nullptr);
        const bool hasConfidence = (hasMotion && motionConfidenceTopLeft != nullptr);

        // CPU pass cache is invalidated; compute GPU pass-suffix cache start pass
        cacheValid = false;
        cachedPassCount = 0;
        const int startPass = computeGpuStartPassIndex(cacheKey, settings, resetHistory);
        const bool useLaminar =
            (laminarInput != nullptr && laminarInput->enabled && startPass < passCount);

        if (hasMotion && !(sparseNvof && sparseNvof->fwdSparse) && !useLaminar) {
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
            HRESULT hr = allocatorPhaseA->Reset();
            if (SUCCEEDED(hr)) {
                hr = commandListPhaseA->Reset(allocatorPhaseA.Get(), nullptr);
            }
            if (FAILED(hr)) return failHr("Reset Laminar Phase A command list", hr);

            ID3D12Resource* lamCurr12 = nullptr;
            ID3D12Resource* lamPrev12 = nullptr;
            if (!laminarFlow.prepareSharedInputs(targetWidth, targetHeight, &lamCurr12,
                                                 &lamPrev12)) {
                commandListPhaseA->Close();
                return fail("LaminarFlow::prepareSharedInputs failed: " + laminarFlow.lastError());
            }

            const bool scaled = (targetWidth != width || targetHeight != height);
            auto encodeAndCopyToLaminar = [&](ID3D12Resource* hostBuf, ID3D12Resource* dstLam12) {
                auto proxyToUav = transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_COMMON,
                                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                commandListPhaseA->ResourceBarrier(1, &proxyToUav);
                gpuPipeline->recordEncodeHostToProxy(commandListPhaseA.Get(), hostBuf,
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
                        transitionBarrier(dstLam12, D3D12_RESOURCE_STATE_COMMON,
                                          D3D12_RESOURCE_STATE_COPY_DEST),
                    };
                    commandListPhaseA->ResourceBarrier(3, toCopy);
                    commandListPhaseA->CopyResource(dstLam12, input.Get());
                    D3D12_RESOURCE_BARRIER backCommon[2]{
                        transitionBarrier(input.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                          D3D12_RESOURCE_STATE_COMMON),
                        transitionBarrier(dstLam12, D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_STATE_COMMON),
                    };
                    commandListPhaseA->ResourceBarrier(2, backCommon);
                } else {
                    D3D12_RESOURCE_BARRIER toCopy[2]{
                        transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                          D3D12_RESOURCE_STATE_COPY_SOURCE),
                        transitionBarrier(dstLam12, D3D12_RESOURCE_STATE_COMMON,
                                          D3D12_RESOURCE_STATE_COPY_DEST),
                    };
                    commandListPhaseA->ResourceBarrier(2, toCopy);
                    commandListPhaseA->CopyResource(dstLam12, proxyFull.Get());
                    D3D12_RESOURCE_BARRIER backCommon[2]{
                        transitionBarrier(proxyFull.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                          D3D12_RESOURCE_STATE_COMMON),
                        transitionBarrier(dstLam12, D3D12_RESOURCE_STATE_COPY_DEST,
                                          D3D12_RESOURCE_STATE_COMMON),
                    };
                    commandListPhaseA->ResourceBarrier(2, backCommon);
                }
            };

            const bool feedPrevFirst = laminarInput->hasPrevFrame && !laminarInput->reusePrev &&
                                       laminarInput->sharedRefInput != nullptr;
            if (feedPrevFirst) {
                encodeAndCopyToLaminar(laminarInput->sharedRefInput, lamPrev12);
            }
            encodeAndCopyToLaminar(sharedHostInput, lamCurr12);

            hr = commandListPhaseA->Close();
            if (FAILED(hr)) return failHr("Close Laminar Phase A command list", hr);

            if (externalFence && waitValue > 0) {
                const HRESULT waitHr = queue->Wait(externalFence, waitValue);
                if (FAILED(waitHr)) return failHr("Laminar Phase A wait on CUDA fence", waitHr);
                externalFenceAlreadyWaited = true;
            }
            ID3D12CommandList* listsA[]{commandListPhaseA.Get()};
            const std::uint64_t internalFenceVal = fenceValue + 1;
            for (auto& lease : leases) lease.submitted(fence.Get(), internalFenceVal);
            if (gpuPipeline) gpuPipeline->markSubmitted(fence.Get(), internalFenceVal);
            queue->ExecuteCommandLists(1, listsA);

            const bool forceReset =
                !laminarInput->hasPrevFrame || resetHistory ||
                (!laminarInput->reusePrev && !feedPrevFirst);
            if (!laminarFlow.executeShared(queue.Get(), targetWidth, targetHeight,
                                           laminarInput->useCpmLk, laminarInput->quality,
                                           feedPrevFirst, forceReset, &lamMotion12)) {
                return fail("LaminarFlow::executeShared failed: " + laminarFlow.lastError());
            }
            effectiveProxyPrepared = true;
        } else if (!proxyAlreadyPrepared) {
            // Wait on previous frame's command allocator before resetting (Phase A already waited if run)
            if (!waitForQueue()) return false;
        }

        if (!resetCommandList()) return false;

        if (!recordPipeline(sharedHostInput, sharedHostOutput, settings, postOpts, resetHistory,
                            hasMotion, hasConfidence, startPass, false, sparseNvof, gpuTemporal,
                            effectiveProxyPrepared, lamMotion12, cacheKey)) {
            return false;
        }

        const HRESULT closeHr = commandList->Close();
        if (FAILED(closeHr)) return failHr("Close GPU shared command list", closeHr);

        const auto submitStart = Clock::now();
        if (timings) {
            timings->prepareMs =
                std::chrono::duration<double, std::milli>(submitStart - prepStart).count();
            timings->passCacheHit = (startPass >= passCount);
            timings->passesExecuted = std::max(0, passCount - startPass);
        }

        if (externalFence && waitValue > 0 && !externalFenceAlreadyWaited) {
            const HRESULT waitHr = queue->Wait(externalFence, waitValue);
            if (FAILED(waitHr)) return failHr("Queue wait on CUDA shared fence", waitHr);
        }

        ID3D12CommandList* lists[]{commandList.Get()};
        const std::uint64_t internalFenceVal = fenceValue + 1;
        for (auto& lease : leases) lease.submitted(fence.Get(), internalFenceVal);
        if (gpuPipeline) gpuPipeline->markSubmitted(fence.Get(), internalFenceVal);
        queue->ExecuteCommandLists(1, lists);

        if (externalFence && signalValue > 0) {
            const HRESULT sigHr = queue->Signal(externalFence, signalValue);
            if (FAILED(sigHr)) return failHr("Queue signal on CUDA shared fence", sigHr);
        }

        if (syncCpu) {
            if (!waitForQueue()) return false;
        } else {
            ++fenceValue;
            const HRESULT sigHr = queue->Signal(fence.Get(), fenceValue);
            if (FAILED(sigHr)) return failHr("Signal internal D3D12 fence", sigHr);
        }

        commitGpuPassCache(cacheKey, settings);

        if (timings) {
            timings->submitWaitMs =
                std::chrono::duration<double, std::milli>(Clock::now() - submitStart).count();
        }
        ++evaluateCount;
        return true;
    }

    bool ensureSession(int reqWidth, int reqHeight, const Feature18Settings& settings,
                       bool resetHistory, bool& configurationChanged) {
        const auto [reqTW, reqTH] =
            computeInferenceExtent(reqWidth, reqHeight, settings.inferenceScalePercent);
        configurationChanged = width != reqWidth || height != reqHeight || targetWidth != reqTW ||
                               targetHeight != reqTH || modelPreset != settings.modelPreset ||
                               passCount != settings.passCount;
        if (configurationChanged && initialized) {
            shutdown();
        }
        if (resetHistory && failureLatched) {
            shutdown();
            failureLatched = false;
        }
        if (failureLatched) {
            return false;
        }
        if (!initialized && !initialize(reqWidth, reqHeight, settings)) {
            const std::string error = lastError;
            shutdown();
            lastError = error;
            failureLatched = true;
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
        std::filesystem::path directory = applicationDataDirectory().parent_path();
        std::error_code ignored;
        std::filesystem::create_directories(directory, ignored);
        std::ofstream stream(directory / L"ResolveDlss5.log",
                             std::ios::out | std::ios::app | std::ios::binary);
        if (stream) {
            stream.write(line.data(), static_cast<std::streamsize>(line.size()));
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
        return false;
    }
    impl_->lastError.clear();
    if (timings)
        timings->totalMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return true;
}

bool Feature18Runtime::canHitGpuPassCache(const GpuFrameCacheKey& key,
                                          const Feature18Settings& settings,
                                          bool resetHistory) const noexcept {
    if (!key.valid || resetHistory || !impl_ || !impl_->initialized) return false;
    std::scoped_lock lock(impl_->mutex);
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
                                             std::uint64_t signalValue) {
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    if (!sharedHostInput || !outCurrProxyRgba8 || width <= 0 || height <= 0 || width > 16384 ||
        height > 16384 || !validColorSettings(settings) || settings.passCount < 1 ||
        settings.passCount > 3) {
        return impl_->fail("Invalid Phase A GPU proxy arguments");
    }
    bool configurationChanged = false;
    if (!impl_->ensureSession(width, height, settings, false, configurationChanged)) {
        return false;
    }
    if (!impl_->prepareProxyPhaseA(sharedHostInput, sharedRefInput, outCurrProxyRgba8,
                                   outPrevProxyRgba8, settings, postOptions, externalFence,
                                   waitValue, signalValue)) {
        impl_->failureLatched = true;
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
    if (timings)
        timings->initializeMs =
            std::chrono::duration<double, std::milli>(Clock::now() - locked).count();

    if (!impl_->evaluateGpuShared(sharedHostInput, sharedHostOutput, settings, postOptions,
                                  resetHistory || configurationChanged, externalFence, waitValue,
                                  signalValue, syncCpu, motionTopLeft, motionConfidenceTopLeft,
                                  timings, sparseNvof, gpuTemporal, cacheKey,
                                  proxyAlreadyPrepared, laminarInput)) {
        impl_->failureLatched = true;
        return false;
    }
    impl_->lastError.clear();
    if (timings)
        timings->totalMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    return true;
}

const std::string& Feature18Runtime::lastError() const noexcept { return impl_->lastError; }
bool Feature18Runtime::ensureDevice() {
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    if (impl_->device) return true;
    return impl_->chooseDevice();
}
ID3D12Device* Feature18Runtime::deviceForPostprocessing() const noexcept {
    return impl_->device.Get();
}
std::shared_ptr<GpuResourcePool> Feature18Runtime::resourcePool() const noexcept {
    return impl_->session ? impl_->session->pool : nullptr;
}
ID3D12CommandQueue* Feature18Runtime::commandQueue() const noexcept { return impl_->queue.Get(); }
LUID Feature18Runtime::adapterLuid() const noexcept {
    return impl_->session ? impl_->session->adapterLuid : LUID{};
}

std::string Feature18Runtime::snippetVersion() const {
    if (impl_->session && !impl_->session->snippetVersion.empty()) {
        return impl_->session->snippetVersion;
    }
    const auto dllPath = resolveSnippetDllPath();
    if (std::filesystem::exists(dllPath)) {
        return queryFileVersionString(dllPath.wstring());
    }
    return "not found";
}

std::string Feature18Runtime::runtimeStatus(bool cudaBridgeActive) const {
    const std::string ver = snippetVersion();
    if (impl_->failureLatched && !impl_->lastError.empty()) {
        return "Error: " + impl_->lastError;
    }
    const std::string backend = cudaBridgeActive ? "CUDA-D3D12 GPU" : "D3D12 GPU";
    if (impl_->initialized) {
        return "Ready · DLSSNR " + ver + " · " + backend;
    }
    return "Standby · DLSSNR " + ver + " · " + backend;
}

void Feature18Runtime::reset() {
    std::scoped_lock executionLock(g_runtimeExecutionMutex);
    std::scoped_lock lock(impl_->mutex);
    impl_->laminarFlow.reset();
    impl_->shutdown();
    impl_->failureLatched = false;
    impl_->lastError.clear();
}

}  // namespace resolve_dlss5
