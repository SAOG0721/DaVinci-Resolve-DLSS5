# Building / 构建

The source uses `src/`, `tests/`, `scripts/`, and `docs/`. SDKs, runtime binaries, generated shaders, build output, and test media stay outside the Git source tree. Visual Studio 2022 C++ x64 (C++20), CMake 3.25+, CUDA Toolkit 12, Resolve OpenFX SDK, NGX/DLSS SDK, [Project Laminar](https://github.com/SAOG0721/Laminar) **v0.5.0** source tree, NVIDIA Optical Flow SDK, FidelityFX SDK **v2.3.0**, DXC/FXC (Windows SDK), and Python 3 for the isolated OFX test host are required.

在本机准备外部依赖，设置环境变量或同名 CMake cache 变量。`LAMINAR_SDK_ROOT` 指向 [Project Laminar](https://github.com/SAOG0721/Laminar) **v0.5.0** 源码根目录（包含 `include/laminar/laminar_engine.h`、`src/laminar_engine.cpp`、`src/laminar_shaders.cpp` 与 `shaders/lam_common.hlsli`）；`FIDELITYFX_SDK_ROOT` 指包含 `Kits/FidelityFX` 的 v2.3.0 根目录；`NVOF_SDK_ROOT` 指直接包含 `nvOpticalFlowCuda.h` 的目录。社区 DLL 用于获授权的本机 GPU 测试，并可随授权二进制包提供；Git 源码仅保留代码与文本许可。

```powershell
$env:DLSS_SDK_ROOT = 'C:\deps\DLSS'
$env:RESOLVE_OFX_SDK_ROOT = 'C:\ProgramData\Blackmagic Design\DaVinci Resolve\Support\Developer\OpenFX'
$env:LAMINAR_SDK_ROOT = 'C:\deps\Laminar'
$env:FIDELITYFX_SDK_ROOT = 'C:\deps\FSR-SDK-v2.3.0'
$env:NVOF_SDK_ROOT = 'C:\deps\NVIDIAOpticalFlowSDK'
$env:DXC_PATH = 'C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\dxc.exe'
$env:DLSSNR_RUNTIME_DLL = 'C:\path\to\nvngx_dlssnr.dll'
# Set FXC_PATH explicitly only if fxc.exe is not beside DXC_PATH.
# Set CUDA_PATH to your CUDA 12 installation if discovery needs help.
```

## CMake presets (recommended)

From the repository root:

```powershell
cmake --preset vs2022-x64
cmake --build --preset release --parallel
ctest --test-dir build\vs2022-x64 -C Release --output-on-failure --output-junit tests\results\v0.6.0\ctest-release.xml
```

For local overrides, copy `CMakeUserPresets.json.example` to the ignored `CMakeUserPresets.json` and fill in dependency paths (including `LAMINAR_SDK_ROOT`). FXC defaults to `fxc.exe` beside `DXC_PATH` (override with `FXC_PATH` if needed).

During build:
- `scripts/Compile-LaminarShaders.ps1` (`CompileLaminarShaders` target) compiles all **19** Project Laminar v0.5.0 Shader Model 5.0 (`cs_5_0`) compute shader entry points with Windows SDK `fxc.exe` (`/nologo /T cs_5_0 /O3 /WX`) into generated C byte-array headers in `build/vs2022-x64/LaminarShaders/`, statically embedded into `ResolveOpticalFlow` and `ResolveDlss5.ofx` (no external `.cso` or `laminar.dll` runtime files).
- `scripts/Compile-NeuralShaders.ps1` compiles all **13** compute shader entry points (`cs_5_1`, including `CopyMotionTexToBuffer` for the Laminar → `TemporalGpu` motion seam) from `src/NeuralShaders.hlsl` into `build/vs2022-x64/NeuralShaders/`.
- `scripts/Compile-TemporalShaders.ps1` compiles `main`/`reduce` from `src/TemporalShader.h` into `build/vs2022-x64/TemporalShaders/`.
- `scripts/Generate-FidelityFXOpticalFlowShaders.ps1` compiles AMD FidelityFX Optical Flow DXIL headers into `build/vs2022-x64/FidelityFXOpticalFlow/`.

The 9 CTest groups cover:
1. `ResolveDlss5.Core` — CPU color pipeline (including HDR Scheme B) & timeline contracts
2. `ResolveDlss5.AntiFlicker` — CPU temporal anti-flicker reference
3. `ResolveDlss5.AntiFlickerGpu` — real D3D12 temporal shader parity
4. `ResolveDlss5.Feature18RuntimeSmoke` — real NGX Feature 18 create/evaluate & two-instance hook
5. `ResolveDlss5.TimelineRuntimeSmoke` — sequential/seek/export timeline history
6. `ResolveDlss5.GpuContracts` — GPU vs CPU parity, HDR Scheme B, 1–3 passes, scaling, ModelPreset, GPU Pass-Suffix Cache (including with Anti-flicker active), zero-copy `CUDA <-> D3D12` bridge + Laminar D3D11↔D3D12 / GPU NVOF + `prevProxy` reuse
7. `ResolveDlss5.OpticalFlow` — Laminar DIS++/CPM-LK, NVOF bidirectional + hardware cost & AMDOF smoke
8. `ResolveDlss5.OfxHarness` — isolated Python OFX suite host (CPU + real `CUDA=1` + Laminar / GPU NVOF + GPU Flow+ anti-flicker)
9. `ResolveDlss5.FusionContracts` — real OFX failure/metadata/recovery & backward-compatibility cases

## Packaging

```powershell
.\scripts\Package-Distribution.ps1 -Validation -RuntimeDll $env:DLSSNR_RUNTIME_DLL
```

This validates the candidate binary against `ctest-release.xml` and `host-evidence.json`, stages a clean archive (`Install.cmd`, `Uninstall.cmd`, `安装说明.txt`, `installer/Manage-Install.ps1`, `installer/Restore.ps1`, and `ResolveDlss5.ofx.bundle/` with statically built-in Laminar v0.5.0, embedded `nvngx_dlssnr.dll` runtime, and third-party licenses including `Laminar-MPL-2.0.txt`), verifies every ZIP entry SHA-256, and writes `dist/ResolveDLSS5-0.6.0-win64.zip`, `.sha256.txt`, and `distribution-audit.json`.

Verify an extracted package non-destructively (no writes to Program Files):

```powershell
.\tests\Verify-MinimalPackage.ps1 -PackageRoot 'C:\temp\extracted\0.6.0'
```

Verify source-tree binary hygiene:

```powershell
.\scripts\Verify-SourceTree.ps1
```

## Performance probe

`ResolveDlss5PerformanceProbe` is an optional diagnostic executable built with the tests and omitted from binary packages. Run it from `build\vs2022-x64\Release\`:

```powershell
.\ResolveDlss5PerformanceProbe.exe 2160 2880 --gpu
```

It reports synthetic CPU stages alongside real GPU timings for CPU-hosted D3D12, zero-copy `CUDA <-> D3D12`, zero-copy sequential playback with Laminar DIS++ / NVOF Balanced, and paused GPU Pass-Suffix Cache hits. These numbers measure standalone GPU pipeline throughput and are distinct from full DaVinci Resolve host playback/Deliver acceptance.
