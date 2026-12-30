// SPDX-License-Identifier: GPL-3.0-only
#include "LaminarFlow.h"

#include <Windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <laminar/laminar_engine.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "ParallelRows.h"

namespace resolve_dlss5 {
namespace {

using Microsoft::WRL::ComPtr;

constexpr int kMinLaminarDim = 32;
constexpr int kMaxLaminarDim = 16384;

std::string formatHr(const char* op, HRESULT hr) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return std::string(op) + " failed (HRESULT " + buf + ")";
}

laminar::Backend selectBackend(bool useCpmLk) noexcept {
    return useCpmLk ? laminar::Backend::CpmLk : laminar::Backend::DisPP;
}

laminar::Preset selectPreset(int quality) noexcept {
    switch (std::clamp(quality, 0, 2)) {
        case 0:
            return laminar::Preset::Fast;
        case 1:
            return laminar::Preset::Balanced;
        default:
            return laminar::Preset::Quality;
    }
}

float halfToFloat(std::uint16_t h) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(h & 0x8000u) << 16;
    const std::uint32_t exp = (h >> 10) & 0x1Fu;
    const std::uint32_t mant = h & 0x03FFu;
    std::uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            std::uint32_t m = mant;
            std::int32_t e = -14;
            while ((m & 0x0400u) == 0) {
                m <<= 1;
                --e;
            }
            m &= 0x03FFu;
            bits = sign | (static_cast<std::uint32_t>(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31u) {
        return 0.0f;
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return std::isfinite(out) ? out : 0.0f;
}

bool createSharedInputPair(ID3D12Device* d3d12Device, ID3D11Device5* dev11, int width, int height,
                           ComPtr<ID3D12Resource>& outTex12, ComPtr<ID3D11Texture2D>& outTex11,
                           ComPtr<ID3D11ShaderResourceView>& outSrv11, std::string& outError) {
    D3D11_TEXTURE2D_DESC desc11{};
    desc11.Width = static_cast<UINT>(width);
    desc11.Height = static_cast<UINT>(height);
    desc11.MipLevels = 1;
    desc11.ArraySize = 1;
    desc11.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc11.SampleDesc.Count = 1;
    desc11.Usage = D3D11_USAGE_DEFAULT;
    desc11.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc11.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

    ComPtr<ID3D11Texture2D> tex11;
    HRESULT hr = dev11->CreateTexture2D(&desc11, nullptr, &tex11);
    if (FAILED(hr)) {
        outError = formatHr("CreateTexture2D(Laminar shared input)", hr);
        return false;
    }

    ComPtr<ID3D11ShaderResourceView> srv11;
    hr = dev11->CreateShaderResourceView(tex11.Get(), nullptr, &srv11);
    if (FAILED(hr)) {
        outError = formatHr("CreateShaderResourceView(Laminar shared input)", hr);
        return false;
    }

    ComPtr<IDXGIResource1> dxgiRes;
    hr = tex11.As(&dxgiRes);
    if (FAILED(hr)) {
        outError = formatHr("QueryInterface(IDXGIResource1 for Laminar shared input)", hr);
        return false;
    }

    HANDLE sharedHandle = nullptr;
    hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle);
    if (FAILED(hr) || !sharedHandle) {
        outError = formatHr("CreateSharedHandle(Laminar shared input)", hr);
        return false;
    }

    ComPtr<ID3D12Resource> tex12;
    hr = d3d12Device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(&tex12));
    CloseHandle(sharedHandle);
    if (FAILED(hr)) {
        outError = formatHr("OpenSharedHandle(Laminar shared input on D3D12)", hr);
        return false;
    }

    outTex12 = std::move(tex12);
    outTex11 = std::move(tex11);
    outSrv11 = std::move(srv11);
    return true;
}

}  // namespace

struct LaminarFlow::Impl {
    // Shared D3D12 <-> D3D11 interop objects
    ComPtr<ID3D12Device> d3d12Device;
    LUID adapterLuid{};
    ComPtr<ID3D11Device5> dev11;
    ComPtr<ID3D11DeviceContext4> ctx11;
    ComPtr<ID3D12Fence> sharedFence12;
    ComPtr<ID3D11Fence> sharedFence11;
    std::uint64_t fenceValue = 0;

    // Standalone D3D11 device/context (used by CPU estimate() when setSharedDevice was not called)
    ComPtr<ID3D11Device> standaloneDev11;
    ComPtr<ID3D11DeviceContext> standaloneCtx11;

    // Single shared D3D12/D3D11 current-frame input texture
    int sharedInW = 0;
    int sharedInH = 0;
    ComPtr<ID3D12Resource> currIn12;
    ComPtr<ID3D11Texture2D> currIn11;
    ComPtr<ID3D11ShaderResourceView> currSrv11;

    // CPU fallback upload & readback textures
    int cpuTexW = 0;
    int cpuTexH = 0;
    ComPtr<ID3D11Texture2D> cpuInputTex;
    ComPtr<ID3D11ShaderResourceView> cpuInputSrv;
    ComPtr<ID3D11Texture2D> cpuStagingTex;
    bool cpuHasPrev = false;

    // Laminar engine state
    laminar::Engine engine;
    bool engineInitialized = false;
    int engineW = 0;
    int engineH = 0;
    laminar::Backend engineBackend = laminar::Backend::DisPP;
    laminar::Preset enginePreset = laminar::Preset::Balanced;
    bool engineSharedOutput = false;
    ID3D11Device* engineDeviceRaw = nullptr;

    // Single cached mapping: Laminar persistent flowBackwardTexture -> opened D3D12 resource
    ComPtr<ID3D11Texture2D> cachedMotion11;
    ComPtr<ID3D12Resource> cachedMotion12;

    // Thread-safe deferred reset & device-removal flags
    std::atomic<bool> pendingReset{true};
    std::atomic<bool> deviceRemoved{false};
    std::string lastError;

    // Destructor only releases ComPtrs and laminar::Engine (which only releases ComPtrs).
    // Zero D3D11 context calls -> 100% safe on Resolve UI thread.
    ~Impl() = default;

    bool checkDevicesRemoved(const char* op) {
        if (dev11) {
            const HRESULT hr11 = dev11->GetDeviceRemovedReason();
            if (FAILED(hr11)) {
                deviceRemoved.store(true, std::memory_order_release);
                lastError = formatHr((std::string(op) + " (D3D11 device removed)").c_str(), hr11);
                return true;
            }
        }
        if (d3d12Device) {
            const HRESULT hr12 = d3d12Device->GetDeviceRemovedReason();
            if (FAILED(hr12)) {
                deviceRemoved.store(true, std::memory_order_release);
                lastError = formatHr((std::string(op) + " (D3D12 device removed)").c_str(), hr12);
                return true;
            }
        }
        return false;
    }

    void releaseEngineAndCaches() noexcept {
        cachedMotion12.Reset();
        cachedMotion11.Reset();
        engine.Shutdown();
        engineInitialized = false;
        engineW = engineH = 0;
        engineSharedOutput = false;
        engineDeviceRaw = nullptr;
        cpuHasPrev = false;
        pendingReset.store(true, std::memory_order_release);
    }

    void releaseSharedD3D11Objects() noexcept {
        releaseEngineAndCaches();
        currSrv11.Reset();
        currIn11.Reset();
        currIn12.Reset();
        sharedInW = sharedInH = 0;
        cpuInputSrv.Reset();
        cpuInputTex.Reset();
        cpuStagingTex.Reset();
        cpuTexW = cpuTexH = 0;
        sharedFence11.Reset();
        sharedFence12.Reset();
        fenceValue = 0;
        ctx11.Reset();
        dev11.Reset();
    }

    void releaseSharedResources() noexcept {
        releaseSharedD3D11Objects();
        d3d12Device.Reset();
        adapterLuid = {};
    }

    void setSharedDevice(ID3D12Device* device, LUID luid) {
        if (d3d12Device.Get() == device && adapterLuid.LowPart == luid.LowPart &&
            adapterLuid.HighPart == luid.HighPart &&
            !deviceRemoved.load(std::memory_order_acquire)) {
            return;
        }
        releaseSharedResources();
        deviceRemoved.store(false, std::memory_order_release);
        lastError.clear();
        if (!device) {
            return;
        }
        // Lazy initialization: store D3D12 device + LUID only; defer creating ID3D11Device5
        // and shared fences until Laminar is actually invoked.
        d3d12Device = device;
        adapterLuid = luid;
    }

    bool ensureSharedD3D11() {
        if (dev11 && ctx11 && sharedFence12 && sharedFence11 &&
            !deviceRemoved.load(std::memory_order_acquire)) {
            return true;
        }
        if (!d3d12Device) {
            if (lastError.empty()) {
                lastError = "LaminarFlow shared D3D12 device not configured";
            }
            return false;
        }
        if (FAILED(d3d12Device->GetDeviceRemovedReason())) {
            checkDevicesRemoved("LaminarFlow::ensureSharedD3D11");
            return false;
        }
        // Clear any partial D3D11 state without losing d3d12Device/adapterLuid so transient
        // creation failures can recover on retry.
        releaseSharedD3D11Objects();
        deviceRemoved.store(false, std::memory_order_release);
        lastError.clear();

        ComPtr<IDXGIFactory4> factory;
        HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
        if (FAILED(hr)) {
            lastError = formatHr("CreateDXGIFactory2(Laminar)", hr);
            return false;
        }

        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapterByLuid(adapterLuid, IID_PPV_ARGS(&adapter));
        if (FAILED(hr) || !adapter) {
            for (UINT i = 0;; ++i) {
                ComPtr<IDXGIAdapter1> candidate;
                if (factory->EnumAdapters1(i, &candidate) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
                    desc.AdapterLuid.LowPart == adapterLuid.LowPart &&
                    desc.AdapterLuid.HighPart == adapterLuid.HighPart) {
                    adapter = std::move(candidate);
                    hr = S_OK;
                    break;
                }
            }
        }
        if (FAILED(hr) || !adapter) {
            lastError = "Matching DXGI adapter LUID not found for Laminar D3D11 interop";
            return false;
        }

        // Explicitly omit D3D11_CREATE_DEVICE_SINGLETHREADED so UI-thread teardown is safe.
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        ComPtr<ID3D11Device> baseDev;
        ComPtr<ID3D11DeviceContext> baseCtx;
        hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels,
                               static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &baseDev,
                               nullptr, &baseCtx);
        if (FAILED(hr)) {
            lastError = formatHr("D3D11CreateDevice(Laminar shared)", hr);
            return false;
        }

        hr = baseDev.As(&dev11);
        if (FAILED(hr)) {
            lastError = formatHr("QueryInterface(ID3D11Device5)", hr);
            releaseSharedD3D11Objects();
            return false;
        }
        hr = baseCtx.As(&ctx11);
        if (FAILED(hr)) {
            lastError = formatHr("QueryInterface(ID3D11DeviceContext4)", hr);
            releaseSharedD3D11Objects();
            return false;
        }

        hr = d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&sharedFence12));
        if (FAILED(hr)) {
            lastError = formatHr("CreateFence(Laminar shared D3D12)", hr);
            releaseSharedD3D11Objects();
            return false;
        }

        HANDLE fenceHandle = nullptr;
        hr = d3d12Device->CreateSharedHandle(sharedFence12.Get(), nullptr, GENERIC_ALL, nullptr,
                                             &fenceHandle);
        if (FAILED(hr) || !fenceHandle) {
            lastError = formatHr("CreateSharedHandle(Laminar shared fence)", hr);
            releaseSharedD3D11Objects();
            return false;
        }

        hr = dev11->OpenSharedFence(fenceHandle, IID_PPV_ARGS(&sharedFence11));
        CloseHandle(fenceHandle);
        if (FAILED(hr)) {
            lastError = formatHr("OpenSharedFence(Laminar D3D11)", hr);
            releaseSharedD3D11Objects();
            return false;
        }

        // Release standalone device if previously created so all paths share one D3D11 device.
        standaloneCtx11.Reset();
        standaloneDev11.Reset();
        return true;
    }

    bool ensureStandaloneD3D11() {
        if (dev11 && ctx11) return true;
        if (standaloneDev11 && standaloneCtx11) return true;

        ComPtr<IDXGIAdapter1> preferredAdapter;
        ComPtr<IDXGIFactory4> factory;
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
            for (UINT i = 0;; ++i) {
                ComPtr<IDXGIAdapter1> candidate;
                if (factory->EnumAdapters1(i, &candidate) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(candidate->GetDesc1(&desc)) && desc.VendorId == 0x10DE &&
                    !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                    preferredAdapter = std::move(candidate);
                    break;
                }
            }
        }

        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        HRESULT hr = E_FAIL;
        if (preferredAdapter) {
            hr = D3D11CreateDevice(preferredAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0,
                                   levels, static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                   &standaloneDev11, nullptr, &standaloneCtx11);
        }
        if (FAILED(hr)) {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION,
                                   &standaloneDev11, nullptr, &standaloneCtx11);
        }
        if (FAILED(hr)) {
            lastError = formatHr("D3D11CreateDevice(Laminar standalone)", hr);
            standaloneCtx11.Reset();
            standaloneDev11.Reset();
            return false;
        }
        return true;
    }

    bool ensureEngine(ID3D11Device* device, ID3D11DeviceContext* context, int width, int height,
                      laminar::Backend backend, laminar::Preset preset, bool sharedOutputs,
                      bool& outReinitialized) {
        outReinitialized = false;
        if (engineInitialized && engineDeviceRaw == device && engineW == width &&
            engineH == height && engineBackend == backend && enginePreset == preset &&
            engineSharedOutput == sharedOutputs) {
            return true;
        }

        // Clear opened D3D12 motion handle before reinitializing Laminar textures.
        cachedMotion12.Reset();
        cachedMotion11.Reset();
        engine.Shutdown();
        engineInitialized = false;
        cpuHasPrev = false;

        laminar::Config cfg{};
        cfg.width = static_cast<std::uint32_t>(width);
        cfg.height = static_cast<std::uint32_t>(height);
        cfg.backend = backend;
        cfg.preset = preset;
        cfg.sharedOutputTextures = sharedOutputs;
        cfg.outputFullResForward = false;
        cfg.enableProfiling = false;

        if (!engine.Initialize(device, context, cfg)) {
            lastError = "Laminar Initialize failed: " + engine.GetLastError();
            return false;
        }

        engineInitialized = true;
        engineW = width;
        engineH = height;
        engineBackend = backend;
        enginePreset = preset;
        engineSharedOutput = sharedOutputs;
        engineDeviceRaw = device;
        outReinitialized = true;
        return true;
    }

    bool prepareSharedInputs(int width, int height, ID3D12Resource** outCurrD3D12) {
        if (outCurrD3D12) *outCurrD3D12 = nullptr;

        if (!outCurrD3D12) {
            lastError = "Null output pointer in LaminarFlow::prepareSharedInputs";
            return false;
        }
        if (width < kMinLaminarDim || height < kMinLaminarDim || width > kMaxLaminarDim ||
            height > kMaxLaminarDim) {
            lastError = "Invalid Laminar shared input dimensions (must be 32..16384)";
            return false;
        }
        if (!ensureSharedD3D11()) {
            return false;
        }
        if (checkDevicesRemoved("LaminarFlow::prepareSharedInputs")) {
            return false;
        }

        if (sharedInW != width || sharedInH != height || !currIn12 || !currSrv11) {
            currSrv11.Reset();
            currIn11.Reset();
            currIn12.Reset();
            sharedInW = sharedInH = 0;

            ComPtr<ID3D12Resource> c12;
            ComPtr<ID3D11Texture2D> c11;
            ComPtr<ID3D11ShaderResourceView> csrv;
            if (!createSharedInputPair(d3d12Device.Get(), dev11.Get(), width, height, c12, c11,
                                       csrv, lastError)) {
                checkDevicesRemoved("LaminarFlow::prepareSharedInputs");
                return false;
            }
            currIn12 = std::move(c12);
            currIn11 = std::move(c11);
            currSrv11 = std::move(csrv);
            sharedInW = width;
            sharedInH = height;
        }

        *outCurrD3D12 = currIn12.Get();
        lastError.clear();
        return true;
    }

    ID3D12Resource* openMotionCached(ID3D11Texture2D* tex11) {
        if (!tex11 || !d3d12Device) {
            lastError = "Missing Laminar flowBackwardTexture or D3D12 device";
            return nullptr;
        }

        if (cachedMotion11.Get() == tex11 && cachedMotion12) {
            return cachedMotion12.Get();
        }
        cachedMotion12.Reset();
        cachedMotion11.Reset();

        ComPtr<IDXGIResource1> dxgiRes;
        HRESULT hr = tex11->QueryInterface(IID_PPV_ARGS(&dxgiRes));
        if (FAILED(hr)) {
            lastError = formatHr("QueryInterface(IDXGIResource1 on Laminar motion)", hr);
            return nullptr;
        }

        HANDLE sharedHandle = nullptr;
        hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle);
        if (FAILED(hr) || !sharedHandle) {
            lastError = formatHr("CreateSharedHandle(Laminar motion)", hr);
            return nullptr;
        }

        ComPtr<ID3D12Resource> res12;
        hr = d3d12Device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(&res12));
        CloseHandle(sharedHandle);
        if (FAILED(hr)) {
            lastError = formatHr("OpenSharedHandle(Laminar motion on D3D12)", hr);
            return nullptr;
        }

        cachedMotion11 = tex11;
        cachedMotion12 = std::move(res12);
        return cachedMotion12.Get();
    }

    bool executeShared(ID3D12CommandQueue* d3d12Queue, int width, int height, bool useCpmLk,
                       int quality, bool forceReset, ID3D12Resource** outMotionD3D12) {
        if (outMotionD3D12) *outMotionD3D12 = nullptr;

        if (!d3d12Queue || !outMotionD3D12) {
            lastError = "Null queue or output pointer in LaminarFlow::executeShared";
            return false;
        }
        if (width < kMinLaminarDim || height < kMinLaminarDim || width > kMaxLaminarDim ||
            height > kMaxLaminarDim) {
            lastError = "Invalid Laminar dimensions (must be 32..16384)";
            return false;
        }
        if (!ensureSharedD3D11()) {
            return false;
        }
        if (checkDevicesRemoved("LaminarFlow::executeShared")) {
            return false;
        }
        if (sharedInW != width || sharedInH != height || !currSrv11) {
            lastError = "LaminarFlow shared input not prepared for requested dimensions";
            return false;
        }

        bool reinitialized = false;
        if (!ensureEngine(dev11.Get(), ctx11.Get(), width, height, selectBackend(useCpmLk),
                          selectPreset(quality), true, reinitialized)) {
            checkDevicesRemoved("LaminarFlow::executeShared(ensureEngine)");
            return false;
        }

        // D3D12 -> D3D11 GPU fence handoff (shared input must already be in D3D12_RESOURCE_STATE_COMMON)
        const std::uint64_t waitVal = ++fenceValue;
        HRESULT hr = d3d12Queue->Signal(sharedFence12.Get(), waitVal);
        if (FAILED(hr)) {
            if (!checkDevicesRemoved("ID3D12CommandQueue::Signal(Laminar input fence)")) {
                lastError = formatHr("ID3D12CommandQueue::Signal(Laminar input fence)", hr);
            }
            return false;
        }
        hr = ctx11->Wait(sharedFence11.Get(), waitVal);
        if (FAILED(hr)) {
            if (!checkDevicesRemoved("ID3D11DeviceContext4::Wait(Laminar input fence)")) {
                lastError = formatHr("ID3D11DeviceContext4::Wait(Laminar input fence)", hr);
            }
            return false;
        }

        const bool hadPendingReset = pendingReset.exchange(false, std::memory_order_acq_rel);
        const bool needReset = forceReset || hadPendingReset || reinitialized;

        laminar::FrameInput currInput{};
        currInput.colorSrv = currSrv11.Get();
        currInput.transfer = laminar::ColorTransfer::SdrGamma;
        currInput.forceReset = needReset;
        if (!engine.Execute(currInput)) {
            pendingReset.store(true, std::memory_order_release);
            if (!checkDevicesRemoved("LaminarFlow::executeShared(Execute)")) {
                lastError = "Laminar Execute failed: " + engine.GetLastError();
            }
            return false;
        }

        // D3D11 -> D3D12 GPU fence handoff
        const std::uint64_t doneVal = ++fenceValue;
        hr = ctx11->Signal(sharedFence11.Get(), doneVal);
        if (FAILED(hr)) {
            if (!checkDevicesRemoved("ID3D11DeviceContext4::Signal(Laminar output fence)")) {
                lastError = formatHr("ID3D11DeviceContext4::Signal(Laminar output fence)", hr);
            }
            return false;
        }
        ctx11->Flush();
        if (checkDevicesRemoved("LaminarFlow::executeShared(post-flush)")) {
            return false;
        }
        hr = d3d12Queue->Wait(sharedFence12.Get(), doneVal);
        if (FAILED(hr)) {
            if (!checkDevicesRemoved("ID3D12CommandQueue::Wait(Laminar output fence)")) {
                lastError = formatHr("ID3D12CommandQueue::Wait(Laminar output fence)", hr);
            }
            return false;
        }

        const laminar::MotionPacketView packet = engine.GetOutputView();
        ID3D12Resource* motion12 = openMotionCached(packet.flowBackwardTexture);
        if (!motion12) {
            checkDevicesRemoved("LaminarFlow::executeShared(openMotionCached)");
            return false;
        }

        *outMotionD3D12 = motion12;
        lastError.clear();
        return true;
    }

    bool ensureCpuTextures(ID3D11Device* device, int width, int height) {
        if (cpuTexW == width && cpuTexH == height && cpuInputTex && cpuInputSrv && cpuStagingTex) {
            return true;
        }
        cpuInputSrv.Reset();
        cpuInputTex.Reset();
        cpuStagingTex.Reset();
        cpuTexW = cpuTexH = 0;

        D3D11_TEXTURE2D_DESC inDesc{};
        inDesc.Width = static_cast<UINT>(width);
        inDesc.Height = static_cast<UINT>(height);
        inDesc.MipLevels = 1;
        inDesc.ArraySize = 1;
        inDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        inDesc.SampleDesc.Count = 1;
        inDesc.Usage = D3D11_USAGE_DEFAULT;
        inDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        HRESULT hr = device->CreateTexture2D(&inDesc, nullptr, &cpuInputTex);
        if (FAILED(hr)) {
            lastError = formatHr("CreateTexture2D(Laminar CPU input)", hr);
            return false;
        }
        hr = device->CreateShaderResourceView(cpuInputTex.Get(), nullptr, &cpuInputSrv);
        if (FAILED(hr)) {
            lastError = formatHr("CreateShaderResourceView(Laminar CPU input)", hr);
            cpuInputTex.Reset();
            return false;
        }

        D3D11_TEXTURE2D_DESC stgDesc{};
        stgDesc.Width = static_cast<UINT>(width);
        stgDesc.Height = static_cast<UINT>(height);
        stgDesc.MipLevels = 1;
        stgDesc.ArraySize = 1;
        stgDesc.Format = DXGI_FORMAT_R16G16_FLOAT;
        stgDesc.SampleDesc.Count = 1;
        stgDesc.Usage = D3D11_USAGE_STAGING;
        stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

        hr = device->CreateTexture2D(&stgDesc, nullptr, &cpuStagingTex);
        if (FAILED(hr)) {
            lastError = formatHr("CreateTexture2D(Laminar CPU staging)", hr);
            cpuInputSrv.Reset();
            cpuInputTex.Reset();
            return false;
        }

        cpuTexW = width;
        cpuTexH = height;
        return true;
    }

    MotionField estimate(const unsigned char* currRgba8, const unsigned char* prevRgba8, int width,
                         int height, bool useCpmLk, int quality, bool reusePrev) {
        if (!currRgba8) {
            throw std::invalid_argument("LaminarFlow::estimate requires non-null currRgba8");
        }
        if (width < kMinLaminarDim || height < kMinLaminarDim || width > kMaxLaminarDim ||
            height > kMaxLaminarDim) {
            throw std::invalid_argument(
                "Invalid Laminar optical flow extent (minimum 32x32, maximum 16384x16384)");
        }

        if (d3d12Device && (!dev11 || !ctx11) && !deviceRemoved.load(std::memory_order_acquire)) {
            ensureSharedD3D11();
        }
        if (!ensureStandaloneD3D11()) {
            throw std::runtime_error(lastError);
        }

        ID3D11Device* device = dev11 ? static_cast<ID3D11Device*>(dev11.Get())
                                     : standaloneDev11.Get();
        ID3D11DeviceContext* context = ctx11 ? static_cast<ID3D11DeviceContext*>(ctx11.Get())
                                             : standaloneCtx11.Get();
        const bool sharedOutputs = (d3d12Device != nullptr && dev11 != nullptr);

        bool reinitialized = false;
        if (!ensureEngine(device, context, width, height, selectBackend(useCpmLk),
                          selectPreset(quality), sharedOutputs, reinitialized)) {
            throw std::runtime_error(lastError);
        }
        if (!ensureCpuTextures(device, width, height)) {
            throw std::runtime_error(lastError);
        }

        const bool hadPendingReset = pendingReset.exchange(false, std::memory_order_acq_rel);
        const bool mustFeedPrev = !reusePrev || reinitialized || hadPendingReset || !cpuHasPrev;
        const UINT rowPitch = static_cast<UINT>(width) * 4u;

        if (mustFeedPrev) {
            if (!prevRgba8) {
                pendingReset.store(true, std::memory_order_release);
                throw std::invalid_argument(
                    "LaminarFlow::estimate requires prevRgba8 when history is not reusable");
            }
            context->UpdateSubresource(cpuInputTex.Get(), 0, nullptr, prevRgba8, rowPitch, 0);
            laminar::FrameInput prevInput{};
            prevInput.colorSrv = cpuInputSrv.Get();
            prevInput.transfer = laminar::ColorTransfer::SdrGamma;
            prevInput.forceReset = true;
            if (!engine.Execute(prevInput)) {
                cpuHasPrev = false;
                pendingReset.store(true, std::memory_order_release);
                lastError = "Laminar Execute(CPU prev) failed: " + engine.GetLastError();
                throw std::runtime_error(lastError);
            }
        }

        context->UpdateSubresource(cpuInputTex.Get(), 0, nullptr, currRgba8, rowPitch, 0);
        laminar::FrameInput currInput{};
        currInput.colorSrv = cpuInputSrv.Get();
        currInput.transfer = laminar::ColorTransfer::SdrGamma;
        currInput.forceReset = false;
        if (!engine.Execute(currInput)) {
            cpuHasPrev = false;
            pendingReset.store(true, std::memory_order_release);
            lastError = "Laminar Execute(CPU curr) failed: " + engine.GetLastError();
            throw std::runtime_error(lastError);
        }
        cpuHasPrev = true;

        const laminar::MotionPacketView packet = engine.GetOutputView();
        if (!packet.flowBackwardTexture) {
            lastError = "Laminar returned null flowBackwardTexture";
            throw std::runtime_error(lastError);
        }

        context->CopyResource(cpuStagingTex.Get(), packet.flowBackwardTexture);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = context->Map(cpuStagingTex.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr) || !mapped.pData) {
            lastError = formatHr("ID3D11DeviceContext::Map(Laminar staging)", hr);
            throw std::runtime_error(lastError);
        }

        MotionField result(static_cast<std::size_t>(width) * height * 2);
        const auto* srcBytes = static_cast<const unsigned char*>(mapped.pData);
        const UINT srcPitch = mapped.RowPitch;

        parallelRows(height, static_cast<std::size_t>(width) * height, [&](int y) noexcept {
            const auto* rowHalf =
                reinterpret_cast<const std::uint16_t*>(srcBytes + static_cast<std::size_t>(y) * srcPitch);
            float* dstRow = result.data() + static_cast<std::size_t>(y) * width * 2;
            for (int x = 0; x < width; ++x) {
                dstRow[static_cast<std::size_t>(x) * 2 + 0] =
                    halfToFloat(rowHalf[static_cast<std::size_t>(x) * 2 + 0]);
                dstRow[static_cast<std::size_t>(x) * 2 + 1] =
                    halfToFloat(rowHalf[static_cast<std::size_t>(x) * 2 + 1]);
            }
        });

        context->Unmap(cpuStagingTex.Get(), 0);
        lastError.clear();
        return result;
    }
};

LaminarFlow::LaminarFlow() : impl_(std::make_unique<Impl>()) {}
LaminarFlow::~LaminarFlow() = default;

void LaminarFlow::setSharedDevice(ID3D12Device* d3d12Device, LUID adapterLuid) {
    impl_->setSharedDevice(d3d12Device, adapterLuid);
}

bool LaminarFlow::prepareSharedInputs(int width, int height, ID3D12Resource** outCurrD3D12) {
    return impl_->prepareSharedInputs(width, height, outCurrD3D12);
}

bool LaminarFlow::executeShared(ID3D12CommandQueue* d3d12Queue, int width, int height,
                                bool useCpmLk, int quality, bool forceReset,
                                ID3D12Resource** outMotionD3D12) {
    return impl_->executeShared(d3d12Queue, width, height, useCpmLk, quality, forceReset,
                                outMotionD3D12);
}

MotionField LaminarFlow::estimate(const unsigned char* currRgba8, const unsigned char* prevRgba8,
                                  int width, int height, bool useCpmLk, int quality,
                                  bool reusePrev) {
    return impl_->estimate(currRgba8, prevRgba8, width, height, useCpmLk, quality, reusePrev);
}

void LaminarFlow::reset() { impl_->pendingReset.store(true, std::memory_order_release); }

bool LaminarFlow::isDeviceRemoved() const noexcept {
    return impl_->deviceRemoved.load(std::memory_order_acquire) ||
           (impl_->dev11 && FAILED(impl_->dev11->GetDeviceRemovedReason())) ||
           (impl_->d3d12Device && FAILED(impl_->d3d12Device->GetDeviceRemovedReason()));
}

const std::string& LaminarFlow::lastError() const noexcept { return impl_->lastError; }

}  // namespace resolve_dlss5
