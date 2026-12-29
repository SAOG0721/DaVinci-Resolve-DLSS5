<div align="center">

# Resolve DLSS5 Neural Filter

Bring **DLSSNR** neural video enhancement into DaVinci Resolve as a native OpenFX filter with full GPU zero-copy acceleration, built-in Project Laminar optical flow, HDR Scheme B color pipelines, and temporal anti-flicker stabilization.

[![Release](https://img.shields.io/github/v/release/SAOG0721/DaVinci-Resolve-DLSS5?label=Release&color=2ea44f)](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases/latest)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078d4)](#requirements)
[![Host](https://img.shields.io/badge/DaVinci%20Resolve-OpenFX%20%C2%B7%20CUDA-302E31)](#requirements)
[![License](https://img.shields.io/badge/License-GPL--3.0-blue)](LICENSE)
[![Origin](https://img.shields.io/badge/Based%20on-Magpie%20Experimental%200.7.2-purple)](https://github.com/SAOG0721/Magpie)

[简体中文](README.md) · [Downloads](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases) · [Installation](#installation--uninstall) · [Quick Start](#quick-start) · [Release Notes](RELEASE-NOTES.md) · [Issues](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/issues)

</div>

> A spin-off OpenFX filter by the author of [Magpie Experimental (大力喜鹊)](https://github.com/SAOG0721/Magpie) and [Project Laminar](https://github.com/SAOG0721/Laminar). **v0.6.0** achieves **Magpie Experimental v0.7.2** parity (including **HDR Scheme B** and shader tiling/fast-path optimizations) and statically integrates **Project Laminar v0.5.0** (`DIS++` / `CPM-LK`) optical flow directly into the plugin binary. Unofficial research software; not affiliated with or endorsed by Blackmagic Design or NVIDIA.

---

## Highlights

- **Built-in Project Laminar v0.5.0 Optical Flow (`DIS++` / `CPM-LK`)**: Statically compiled into `ResolveDlss5.ofx` with 19 embedded SM 5.0 compute shaders (zero extra DLLs beyond `nvngx_dlssnr.dll`, no NVOF hardware block or `nvofapi64.dll` dependency). Defaults to **`Laminar DIS++` (`Quality`)** via **zero-copy D3D11 ↔ D3D12 shared-fence interop** (accelerating both CUDA zero-copy and CPU fallback paths) with **1-frame instantaneous Scene Cut Detection (SCD)**, **1D periodic anti-shattering**, and **static HUD/title zero-drift lock**, alongside **NVIDIA Optical Flow**, **AMD FidelityFX**, and Fusion **`MotionVectors`**.
- **Full GPU Zero-Copy Pipeline & Shader Optimizations**: Resolve CUDA VRAM connects directly to D3D12/D3D11 optical flow, DLSSNR, GPU anti-flicker, and **GPU Pass-Suffix Caching** (now active even when GPU Anti-flicker is enabled). Combined with the 15-pow neutral Oklab bypass, 12-iteration `MapLab` bisection, `10×10` LDS tiling in `PrepareResidual` and `TemporalShader`, 100%-scale single-pass direct composite, and a shared `GpuResourcePool`, the standalone RTX 5070 Ti GPU probe at `2160×2880 @ 75%` measures **`6.97 ms/frame` (`143.5 FPS`)** with default `Laminar DIS++ Quality` (`Fast`: **`5.99 ms` / `167.0 FPS`**) and **`1.16 ms` (`859.5 FPS`)** on paused GPU Pass-Suffix Cache hits.
- **Magpie 0.7.2 HDR Scheme B & Full Color Pipeline**: Supports `sRGB`, `Rec.709 (Gamma 2.4)`, `Rec.2020 PQ`, `Rec.2020 HLG`, `Linear Rec.709`, and `Linear Rec.2020`. HDR spaces use **Log-sRGB proxy encoding + white-normalized linear Oklab residual shaping + Catmull-Rom HDR min/max anti-ringing + 100% direct linear backfill + white-normalized temporal guide `w/(1+|w|)`**, eliminating highlight banding/hue shifts while preserving wide-gamut values.
- **One-Click Magpie 0.7.2 Preset & Seamless Backward Compatibility**: Adds an **`Apply Magpie 0.7.2 Preset`** push button under `Color & Tone` while keeping individual slider defaults neutral and appending new flow choices at the end so **v0.3–v0.5 saved DaVinci Resolve projects and Fusion compositions keep their exact serialized choice indices**; includes a draggable Viewer `Split View` wipe, 8 residual diagnostic views, and a one-click installer bundling the `310.9.16.0` community runtime.

<details>
<summary>Expand: Standalone RTX 5070 Ti GPU Probe Benchmarks (2160×2880)</summary>

Measured with the standalone GPU pipeline probe (`ResolveDlss5PerformanceProbe.exe 2160 2880 --gpu`) on an **RTX 5070 Ti**. These figures reflect standalone GPU zero-copy pipeline throughput and are distinct from live DaVinci Resolve host playback/Deliver frame rates:

| Scenario (`2160×2880`, `75%` = `1620×2160`) | Time (ms) | Throughput (FPS) | Notes |
| :--- | :---: | :---: | --- |
| **`Laminar DIS++ Fast` + DLSSNR @ 75%** | **5.99 ms** | **167.0 FPS** | Lowest-latency flow guidance |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75%** | **6.31 ms** | **158.5 FPS** | Forward-backward consistency + hole fill |
| **`Laminar DIS++ Quality` + DLSSNR @ 75% (Default)** | **6.97 ms** | **143.5 FPS** | **32% faster** than v0.5.0 default `NVOF Balanced` (`10.27 ms`) |
| **`Laminar CPM-LK Quality` + DLSSNR @ 75%** | **7.35 ms** | **136.1 FPS** | PatchMatch/JFA sharp motion boundaries |
| **`NVOF Balanced` + DLSSNR @ 75%** | **8.35 ms** | **119.8 FPS** | Improved from `10.27 ms` in v0.5.0 |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%** (full-res) | **10.09 ms** | **99.2 FPS** | **33% faster** than v0.5.0 `NVOF Balanced` 100% (`14.99 ms`) |
| **`NVOF Balanced` + DLSSNR @ 100%** (full-res) | **13.25 ms** | **75.5 FPS** | Improved from `14.99 ms` in v0.5.0 |
| **HDR PQ (Scheme B, Flow=None) @ 75%** | **5.33 ms** | **187.8 FPS** | Log-sRGB + white-normalized linear backfill |
| **SDR Frequency Split (Flow=None) @ 75% / 100%** | **5.23 / 7.47 ms** | **191.0 / 133.9 FPS** | `10×10` LDS tiling + 100% direct composite |
| **Paused Tweak (GPU Pass-Suffix Cache Hit @ 75%)** | **1.16 ms** | **859.5 FPS** | Improved from `1.48 ms` in v0.5.0; now active with AF |

</details>

---

## Requirements

- **OS & Host**: Windows 10 / 11 x64; DaVinci Resolve 20 or later (**CUDA** GPU processing mode recommended in Resolve Preferences for full GPU zero-copy acceleration).
- **GPU & Driver**: An NVIDIA RTX GPU (RTX 40 / 50 series recommended) and driver compatible with DLSSNR.
- **Scope**: Same-resolution neural enhancement only; no Super Resolution or Frame Generation.

---

## Installation & Uninstall

Download the latest **`ResolveDLSS5-0.6.0-win64.zip`** from [Releases](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases) and **extract the entire archive**. Close DaVinci Resolve before installing or uninstalling.

### Option 1: One-Click Installer Script (Recommended)

1. Double-click **`Install.cmd`** inside the extracted folder.
2. It verifies the plugin and runtime checksums/exports, checks that DaVinci Resolve is closed, automatically requests Administrator (UAC) elevation, backs up any existing bundle to `%LOCALAPPDATA%\ResolveDlss5\Backups` with a `receipt.json`, and installs the plugin.
3. **Uninstall**: Close DaVinci Resolve and double-click **`Uninstall.cmd`** to remove only `ResolveDlss5.ofx.bundle` without touching Resolve or other OFX plugins.

### Option 2: Manual Copy

1. Extract the downloaded ZIP completely and close DaVinci Resolve.
2. Copy the entire **`ResolveDlss5.ofx.bundle`** folder into:
   ```text
   C:\Program Files\Common Files\OFX\Plugins\
   ```
3. Launch DaVinci Resolve. To uninstall manually, simply delete `ResolveDlss5.ofx.bundle`.

> Project Laminar v0.5.0 optical flow is statically built into `ResolveDlss5.ofx` — no extra DLL is needed beyond `runtime\nvngx_dlssnr.dll`. Keep the bundle's internal folder structure intact and never copy `nvngx_dlssnr.dll` into the DaVinci Resolve installation directory.

<details>
<summary>Expand: Installed directory layout</summary>

```text
C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle\
└── Contents\
    ├── LICENSE
    ├── THIRD_PARTY_NOTICES.md
    ├── package.json
    ├── licenses\
    │   ├── AMD-FidelityFX-MIT.txt
    │   ├── Laminar-MPL-2.0.txt
    │   ├── NVIDIA-OpticalFlow-MIT.txt
    │   ├── NVIDIA-RTX-SDK.txt
    │   └── OFX-Support-Library-BSD-3-Clause.txt
    └── Win64\
        ├── ResolveDlss5.ofx            # OpenFX plugin binary (statically includes Laminar v0.5.0)
        └── runtime\
            └── nvngx_dlssnr.dll        # Bundled 310.9.16.0 community runtime
```

</details>

<details>
<summary>Expand: Rollback & switching to the NVIDIA original RTX 50 runtime</summary>

- **Rollback**: Before overwriting an existing installation, `Install.cmd` saves a backup and `receipt.json` under `%LOCALAPPDATA%\ResolveDlss5\Backups\<timestamp>\`. Close Resolve and run in an elevated PowerShell:
  ```powershell
  .\installer\Restore.ps1 -Receipt "<path-to-receipt.json>" -Apply
  ```
- **Custom / NVIDIA Original RTX 50 `nvngx_dlssnr.dll`**: The release archive bundles the `310.9.16.0` community compatibility runtime (same build as Magpie Experimental 0.7.2). To install a different compatible DLL (such as the NVIDIA original RTX 50 build), **drag the DLL file onto `Install.cmd`**, or replace `ResolveDlss5.ofx.bundle\Contents\Win64\runtime\nvngx_dlssnr.dll` after manual installation.

</details>

---

## Quick Start

1. Launch DaVinci Resolve, open **Effects → OpenFX → DLSS Experimental** on the Edit, Color, or Fusion page, and apply **DLSS Neural Video Experimental**.
2. Set **Input Encoding** in the top quick bar to match your clip's color space. Optionally click **`Apply Magpie 0.7.2 Preset`** under **Color & Tone** to load Magpie 0.7.2's recommended profile, and switch **Output View** (under **Compare & Diagnostics**) to **Split View** to drag the wipe bar directly in the Resolve Viewer.
3. **4K / High-Resolution Performance Tips**:
   - Lower **Inference Scale (%)** under **Neural Passes & Scale** to **`50%–75%`** for a major speedup with minimal detail loss.
   - Switch **Model Preset** to **`CC Small FP8 (Fast)`** (or use `Apply Magpie 0.7.2 Preset`) for lower VRAM and faster inference.
   - Switch **Laminar Flow Quality** to **`Fast`**, or set **Flow Method** to **`None`** on locked-off tripod shots.

| Inspector Section | Main Controls |
| --- | --- |
| **Top Quick Bar** | `Input Encoding` (6 SDR/HDR spaces), `Model Preset`, `Overall Strength`, `Output Mix` |
| **Color & Tone** | `Apply Magpie 0.7.2 Preset` (one-click profile), `Chroma Strength`, `Lightness`, `Midtone`, `Shadow / Darkening`, `Highlight / Brightening` |
| **Protection & Frequency** | `Chroma / Hue / Shadow / Highlight Protection`, `Overcorrection Limit`, `Low / High Frequency` |
| **Neural Passes & Scale** | `Pass Count` (1–3), `Inference Scale (%)` (25–100%), per-pass `Style / Intensity / Local Tone / Structure / Skin / Auto Mask / UI Correction` |
| **HDR Reference** | Shown automatically for PQ / HLG / Linear (HDR Scheme B): `Reference White`, `Peak Luminance`, `Paper-White Scale`, `HDR Strength` |
| **Motion & Anti-flicker** | `Flow Method` (`None` / `AMD FidelityFX` / `NVIDIA Optical Flow` / **`Laminar DIS++` [Default]** / **`Laminar CPM-LK`**), quality presets (`Fast / Balanced / Quality`, etc.), Fusion-only `External MV`, 5 `Anti-flicker` modes + `AF Flow Provider` |
| **Compare & Diagnostics** | `Output View` (with draggable `Split View`), `Residual Diagnostic` (8 maps), `Premultiplied Alpha`, `Runtime Status`, `Enable NR`, `Reset History` |

<details>
<summary>Expand: Advanced guides (Anti-flicker, MotionVectors & Runtime)</summary>

- **Anti-flicker guide**: See [docs/ANTI_FLICKER.md](docs/ANTI_FLICKER.md).
- **Optical flow & Fusion `MotionVectors` guide**: See [docs/MOTION_VECTORS.md](docs/MOTION_VECTORS.md).
- **Runtime dependencies**: See [docs/runtime-dependencies.md](docs/runtime-dependencies.md).

</details>

---

## Troubleshooting & Support

- **Filter missing in Resolve?**
  - Verify `C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle\Contents\Win64\ResolveDlss5.ofx` exists (no extra nested `0.6.0` folder) and restart DaVinci Resolve completely.
- **Playback feels slow?**
  - Confirm DaVinci Resolve is set to **CUDA** GPU processing mode (`Preferences → System → Memory and GPU`).
  - Check `%LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log` for `CUDA-D3D12 zero-copy render ms: ... flow=laminar-dis` (or `flow=nvof` / `flow=off`).
- **Reporting issues**: Submit an [issue](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/issues) attaching `%LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log`, Resolve version, GPU model, driver version, and steps to reproduce.

---

## Building & License

- **Build guide**: Dependencies (including `LAMINAR_SDK_ROOT`), CMake presets, 9 CTest suites, and performance probe commands are in [docs/BUILDING.md](docs/BUILDING.md).
- **Package guide**: Also bundled inside the ZIP as `安装说明.txt` ([docs/RELEASE_INSTALL.md](docs/RELEASE_INSTALL.md)).
- **License & binary boundary**: Plugin source is licensed under **GNU GPL v3 (GPL-3.0-only)** ([LICENSE](LICENSE)), with statically compiled Project Laminar v0.5.0 (`MPL-2.0`) combined under GPL-3.0-only per MPL-2.0 §3.3; Git source and source archives contain no DLLs or SDKs. Third-party licenses and community runtime notices are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
