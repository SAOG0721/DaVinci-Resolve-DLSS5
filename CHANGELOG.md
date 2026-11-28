# Changelog

All notable project changes are documented here.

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
