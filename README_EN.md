<div align="center">

# Resolve DLSS5 Neural Filter

Bring **DLSSNR** neural video enhancement into DaVinci Resolve as a native OpenFX filter with full GPU zero-copy acceleration, SDR/HDR color pipelines, and optical-flow temporal stabilization.

[![Release](https://img.shields.io/github/v/release/SAOG0721/DaVinci-Resolve-DLSS5?label=Release&color=2ea44f)](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases/latest)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078d4)](#requirements)
[![Host](https://img.shields.io/badge/DaVinci%20Resolve-OpenFX%20%C2%B7%20CUDA-302E31)](#requirements)
[![License](https://img.shields.io/badge/License-GPL--3.0-blue)](LICENSE)
[![Origin](https://img.shields.io/badge/Based%20on-Magpie%20Experimental-purple)](https://github.com/SAOG0721/Magpie)

[简体中文](README.md) · [Downloads](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases) · [Installation](#installation--uninstall) · [Quick Start](#quick-start) · [Release Notes](RELEASE-NOTES.md) · [Issues](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/issues)

</div>

> A spin-off OpenFX filter by the author of [Magpie Experimental (大力喜鹊)](https://github.com/SAOG0721/Magpie), bringing its v0.6.14 DLSSNR enhancement, Oklab color/protection controls, manual inference scaling, bidirectional NVOF, and anti-flicker into DaVinci Resolve. Unofficial research software; not affiliated with or endorsed by Blackmagic Design or NVIDIA.

---

## Highlights

- **Full GPU Zero-Copy Pipeline (CUDA ↔ D3D12)**: Resolve CUDA VRAM connects directly to D3D12 Compute and DLSSNR with GPU-native async NVOF, GPU-native anti-flicker, and GPU Pass-Suffix Caching — zero CPU pixel copies per frame. On an RTX 5070 Ti at `2160×2880 @ 75%` with NVOF Balanced, steady-state rendering measures **`~10.3 ms/frame`** (`~97 FPS`), and paused same-frame parameter tweaks hit the GPU cache in **`~1.5 ms`**.
- **Magpie 0.6.14 Algorithm Parity**: 1–3 chained NR passes, global `Automatic / HT / CC Small FP8` model presets, manual `25%–100%` inference scaling (Lanczos2 downsample + Catmull-Rom residual upsample), full Oklab tone/chroma/midtone/protection controls, frequency-before-Oklab residual shaping, and 8 residual diagnostic views.
- **Full SDR / HDR Color Pipeline**: Supports `sRGB`, `Rec.709 (Gamma 2.4)`, `Rec.2020 PQ`, `Rec.2020 HLG`, `Linear Rec.709`, and `Linear Rec.2020` (automatically revealing `HDR Reference` controls for HDR spaces) while preserving source and premultiplied alpha.
- **Optical Flow & Temporal Anti-flicker**: Async **NVIDIA Optical Flow** (bidirectional consistency + hardware cost confidence, defaulting to `Balanced`), **AMD FidelityFX** optical flow, Fusion external **`MotionVectors`** clip support, and 5 anti-flicker modes (`Off / Static / Flow / Flow+ / Low Frequency`).
- **Redesigned Inspector & Interactive Split Wipe**: Clean top quick bar + 6 logical groups, draggable Viewer wipe bar for `Split View`, hidden legacy v0.3/v0.4 compatibility parameters, and a ready-to-run release archive bundling the `310.9.16.0` community runtime with **one-click install/uninstall** or **manual folder copy**.

---

## Requirements

- **OS & Host**: Windows 10 / 11 x64; DaVinci Resolve 20 or later (**CUDA** GPU processing mode recommended in Resolve Preferences for full GPU zero-copy acceleration).
- **GPU & Driver**: An NVIDIA RTX GPU (RTX 40 / 50 series recommended) and driver compatible with DLSSNR.
- **Scope**: Same-resolution neural enhancement only; no Super Resolution or Frame Generation.

---

## Installation & Uninstall

Download the latest **`ResolveDLSS5-x.x.x-win64.zip`** from [Releases](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases) and **extract the entire archive**. Close DaVinci Resolve before installing or uninstalling.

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

> Keep the bundle's internal folder structure intact. Never copy `nvngx_dlssnr.dll` into the DaVinci Resolve installation directory or overwrite system/game NGX DLLs.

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
    │   ├── NVIDIA-OpticalFlow-MIT.txt
    │   ├── NVIDIA-RTX-SDK.txt
    │   └── OFX-Support-Library-BSD-3-Clause.txt
    └── Win64\
        ├── ResolveDlss5.ofx            # OpenFX plugin binary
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
- **Custom / NVIDIA Original RTX 50 `nvngx_dlssnr.dll`**: The release archive bundles the `310.9.16.0` community compatibility runtime (same build as Magpie Experimental 0.6.14). To install a different compatible DLL (such as the NVIDIA original RTX 50 build), **drag the DLL file onto `Install.cmd`**, or replace `ResolveDlss5.ofx.bundle\Contents\Win64\runtime\nvngx_dlssnr.dll` after manual installation.

</details>

---

## Quick Start

1. Launch DaVinci Resolve, open **Effects → OpenFX → DLSS Experimental** on the Edit, Color, or Fusion page, and apply **DLSS Neural Video Experimental**.
2. Set **Input Encoding** in the top quick bar to match your clip's color space, then switch **Output View** (under **Compare & Diagnostics**) to **Split View** to drag the wipe bar directly in the Resolve Viewer while dialing in **Overall Strength**, **Output Mix**, and **Color & Tone**.
3. **4K / High-Resolution Performance Tips**:
   - Lower **Inference Scale (%)** under **Neural Passes & Scale** to **`50%–75%`** for a large speedup with minimal detail loss.
   - Switch **Model Preset** to **`CC Small FP8 (Fast)`** for lower VRAM and faster inference.
   - For static shots that do not need motion guidance, set **Flow Method** to **`None`** under **Motion & Anti-flicker**.

| Inspector Section | Main Controls |
| --- | --- |
| **Top Quick Bar** | `Input Encoding` (6 SDR/HDR spaces), `Model Preset`, `Overall Strength`, `Output Mix` |
| **Color & Tone** | `Chroma Strength`, `Lightness`, `Midtone`, `Shadow / Darkening`, `Highlight / Brightening` |
| **Protection & Frequency** | `Chroma / Hue / Shadow / Highlight Protection`, `Overcorrection Limit`, `Low / High Frequency` |
| **Neural Passes & Scale** | `Pass Count` (1–3), `Inference Scale (%)` (25–100%), per-pass `Style / Intensity / Local Tone / Structure / Skin / Auto Mask / UI Correction` |
| **HDR Reference** | Shown automatically for PQ / HLG / Linear: `Reference White`, `Peak Luminance`, `Paper-White Scale`, `HDR Strength` |
| **Motion & Anti-flicker** | `Flow Method` (None / AMD / NVIDIA), quality settings, Fusion-only `External MV`, 5 `Anti-flicker` modes + strength/response/FPS override |
| **Compare & Diagnostics** | `Output View` (with draggable `Split View`), `Residual Diagnostic` (8 maps), `Premultiplied Alpha`, `Runtime Status`, `Enable NR`, `Reset History` |

<details>
<summary>Expand: Advanced guides (Anti-flicker & Fusion MotionVectors)</summary>

- **Anti-flicker guide**: See [docs/ANTI_FLICKER.md](docs/ANTI_FLICKER.md).
- **Optical flow & Fusion `MotionVectors` guide**: See [docs/MOTION_VECTORS.md](docs/MOTION_VECTORS.md).

</details>

---

## Troubleshooting & Support

- **Filter missing in Resolve?**
  - Verify `C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle\Contents\Win64\ResolveDlss5.ofx` exists (no extra nested `0.5.0` folder) and restart DaVinci Resolve completely.
- **Playback feels slow?**
  - Confirm DaVinci Resolve is set to **CUDA** GPU processing mode (`Preferences → System → Memory and GPU`).
  - Check `%LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log` for `CUDA-D3D12 zero-copy render ms: ... nvof=gpu`.
- **Reporting issues**: Submit an [issue](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/issues) attaching `%LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log`, Resolve version, GPU model, driver version, and steps to reproduce.

---

## Building & License

- **Build guide**: Dependencies, CMake presets, 9 CTest suites, and performance probe commands are in [docs/BUILDING.md](docs/BUILDING.md).
- **Package guide**: Also bundled inside the ZIP as `安装说明.txt` ([docs/RELEASE_INSTALL.md](docs/RELEASE_INSTALL.md)).
- **License & binary boundary**: Plugin source is licensed under **GNU GPL v3 (GPL-3.0-only)** ([LICENSE](LICENSE)); Git source and source archives contain no DLLs or SDKs. Third-party licenses and community runtime notices are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
