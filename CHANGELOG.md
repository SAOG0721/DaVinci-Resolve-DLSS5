# Changelog

All notable project changes are documented here.

## [0.6.0] - 2026-12-29

- **Project Laminar v0.5.0 Optical Flow Integration (`Laminar DIS++` & `Laminar CPM-LK`)**:
  - Statically compiled [Project Laminar](https://github.com/SAOG0721/Laminar) **v0.5.0** (`MPL-2.0`, combined under `GPL-3.0-only` per MPL-2.0 §3.3) and all 19 Shader Model 5.0 (`cs_5_0`) compute shaders directly into `ResolveDlss5.ofx` via `LAMINAR_SDK_ROOT` and `scripts/Compile-LaminarShaders.ps1` (zero extra runtime DLLs beyond `nvngx_dlssnr.dll` `310.9.16.0`, no NVOF hardware or `nvofapi64.dll` requirement).
  - Appended **`Laminar DIS++`** (new default, index `3`) and **`Laminar CPM-LK`** (index `4`) to `Flow Method`, plus indices `2` and `3` on `AF Flow Provider`, with a shared **`Laminar Flow Quality`** (`Fast / Balanced / Quality`, default `Quality`) selector — preserving exact 0-based `ChoiceParam` indices for all v0.3–v0.5 saved DaVinci Resolve timelines and Fusion `.setting` compositions.
  - Added `LaminarFlow` zero-copy D3D11 ↔ D3D12 interop (`ID3D11Device5` on matching adapter LUID, NT-handle shared input & `R16G16_FLOAT` `flowBackwardTexture` with 12-slot LRU resource cache, shared `ID3D11Fence` ↔ `ID3D12Fence`, sequential 1-frame proxy reuse without re-fetching `t - 1`, seek two-frame warmup, UI-thread-safe atomic reset and teardown, and D3D11 GPU acceleration on CPU fallback paths), bringing **1-frame instantaneous Scene Cut Detection (SCD)**, **1D periodic anti-shattering**, and **static HUD/title persistence lock**.
- **Magpie Experimental v0.7.2 HDR Scheme B Overhaul**:
  - Replaced v0.5.0's `asinh` HDR curve across `ColorPipeline.cpp`, `NeuralShaders.hlsl`, `AntiFlicker.cpp`, and `TemporalGpu.cpp` (3-way CPU/GPU lockstep) with **HDR Scheme B**: `Log-sRGB` proxy encoding (`EncodeProxyNormalized` / `DecodeProxyNormalized`), white-normalized linear Oklab residual & `3×3` bilateral frequency split (`DetailGuide(c) = c / (1 + |c|)`, adaptive `hiStart = 0.85 .. cbrt(hdrPeakScale)`), `<100%` Catmull-Rom HDR neighborhood min/max anti-ringing clamp, 100%-scale direct linear delta backfill (preserving wide-gamut/negative values), and white-normalized temporal guide `w / (1 + |w|)`.
- **Shader, Compute Pipeline & Memory Pool Optimizations**:
  - Eliminated the "15-pow trap" by scaling `Overall Strength` before checking Oklab neutrality, reduced `MapLab` gamut bisection from `24` to `12` iterations, added `10×10` `groupshared` LDS tiling in `PrepareResidual` and `TemporalShader.h` (with center-pixel `(0,0)` early rejection), added a 100%-scale non-diagnostic single-pass direct composite fast path, added the 13th neural shader `CopyMotionTexToBuffer` for the Laminar → `TemporalGpu` full-resolution motion seam, and shared `Feature18Runtime`'s `GpuResourcePool` with `TemporalGpu`.
  - Standalone RTX 5070 Ti GPU probe (`ResolveDlss5PerformanceProbe.exe 2160 2880 --gpu`) reaches **`6.97 ms` (`143.5 FPS`)** at `75%` (`5.99 ms` / `167.0 FPS` on `Fast`) and **`10.09 ms` (`99.2 FPS`)** at `100%` with default `Laminar DIS++ Quality` (vs v0.5.0 `NVOF Balanced` `10.27 ms` / `14.99 ms`), **`5.33 ms` (`187.8 FPS`)** on `HDR PQ @ 75%`, and **`1.16 ms` (`859.5 FPS`)** on GPU Pass-Suffix Cache hits.
- **UI Preset, Caching & Temporal Consistency Fixes**:
  - Added an **`Apply Magpie 0.7.2 Preset`** push button under `Color & Tone` while keeping individual parameter defaults neutral for backward compatibility.
  - Enabled **GPU Pass-Suffix Cache** hits while GPU Anti-flicker is active, fixed detail/protection/HDR slider edits not invalidating GPU `TemporalGpu` history during sequential CUDA playback, ensured repeated identical `sameFrame` renders do not double-accumulate GPU temporal history, and aligned CPU fallback NVOF `Performance` (`4×4 / FAST`) unidirectional behavior with GPU NVOF.
  - Added `docs/licenses/Laminar-MPL-2.0.txt`, updated `scripts/Manage-Install.ps1` for `0.6.0` manifests, and expanded all 9 Release CTest suites (`9/9 PASS`).

## 0.5.0 - 2026-11-28

- **DaVinci Resolve Inspector Redesign**:
  - Reorganized controls into a clean top quick bar (`Input Encoding`, `Model Preset`, `Overall Strength`, `Output Mix`) and 6 purposeful groups (`Color & Tone`, `Protection & Frequency`, `Neural Passes & Scale`, conditional `HDR Reference`, merged `Motion & Anti-flicker`, and `Compare & Diagnostics`).
  - Removed duplicate `sRGB` options, replaced the redundant `Advanced` checkbox with a native collapsed `Protection & Frequency` group, aligned Pass 1–3 parameter order (defaulting `Skin Structure` to `0.00`), hid Fusion-only `External MV` controls on Edit/Color pages, refined display ranges/digits, and retained legacy v0.3/v0.4 parameters as hidden compatibility fields.
- **Magpie Experimental v0.6.14 Parity & DLSSNR `310.9.16.0`**:
  - Updated bundled runtime to DLSSNR `310.9.16.0` (verified with both community and RTX 50 NVIDIA original DLLs), added PE version reporting in `Runtime Status`, global `Model Preset` (`Automatic`, `HT`, `CC Small FP8`), `Midtone` strength, `Chroma Protection`, frequency-before-Oklab residual order, 8 residual diagnostic views (auto-bypassing anti-flicker), Flow+ opposite-sign smooth support reset, manual `Inference Scale (%)` (`25-100%`, Lanczos2 downsample + Catmull-Rom upsample), bounded D3D12 fence waits + `NVSDK_NGX_Parameter_ResourceReleaseCallback`, and bidirectional NVOF consistency with hardware cost confidence (defaulting NVOF quality to `Balanced` `4/MEDIUM`).
- **Full Zero-Copy GPU Pipeline (CUDA ↔ D3D12 + GPU NVOF + GPU Anti-flicker)**:
  - Added `OFX::OverlayInteract` draggable Split View wipe bar in Resolve Viewer (`Split Position`).
  - Moved host-to-proxy encoding, downsampling, NVOF proxy packing/densification, Oklab/frequency/protection, temporal input preparation, upsampling, compositing, and output view onto a unified D3D12 compute shader pipeline (`NeuralShaders.hlsl`) with GPU Pass-Suffix Caching.
  - Added Resolve `CUDA <-> D3D12` zero-CPU-copy shared external memory/semaphore bridge (`setSupportsCudaRender(true)` + `setSupportsCudaStream(true)` with LUID validation, two-stage async GPU synchronization, ping-pong VRAM proxy reuse on sequential frames, GPU-native async CUDA NVOF via `nvOFSetIOCudaStreams`, and GPU-native `TemporalGpu::recordGpu`).
  - Fixed Resolve Edit drag-out `0xC0000005` crash on CUDA reference/source buffers and `nvcuda.dll` teardown crash on non-CUDA UI threads; replaced per-frame transient CPU staging allocations with reusable buffers and fast parallel 256-bit fingerprinting; shared the D3D12 device with AMD FidelityFX Optical Flow.
- **One-Click Installer, Packaging & Documentation Overhaul**:
  - Added double-click `Install.cmd` / `Uninstall.cmd` + bilingual `installer/Manage-Install.ps1` (auto Resolve check, auto UAC elevation, atomic backup + `receipt.json`, drag-and-drop custom `nvngx_dlssnr.dll` support, and clean uninstall) alongside manual `ResolveDlss5.ofx.bundle` installation.
  - Bundled all third-party license texts inside `ResolveDlss5.ofx.bundle/Contents/licenses/` and rewrote `README.md`, `README_EN.md`, `RELEASE-NOTES.md`, and `docs/RELEASE_INSTALL.md` (`安装说明.txt`).
  - Relicensed plugin source to **GNU GPL v3 (`GPL-3.0-only`)** to align with Magpie Experimental.

## 0.3.1-experimental - 2026-08-31

- Normalized OpenFX bottom-left row order to D3D12 top-left texture order on
  upload and readback.
- Fixed the DLSS debug indicator appearing in the upper-left instead of the
  lower-left, without changing the final image orientation.

## 0.3.0-experimental - 2026-08-30

- Added a native Windows x64 OpenFX filter for DaVinci Resolve.
- Added same-resolution Feature 18 processing with zero motion/depth guidance.
- Exposed the recovered RenoDX/RenderShade-style neural rendering controls.
- Added source-frame fallback, persistent diagnostics, difference view, and split view.
- Fixed Resolve multi-instance operation with a process-level reference-counted IAT hook.
- Added a two-live-runtime Feature 18 smoke test and verified Resolve-host processing.
