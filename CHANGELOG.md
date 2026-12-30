# Changelog

All notable project changes are documented here.

## [0.6.0] - 2026-12-30

- **Project Laminar v0.5.0 Optical Flow Integration (`Laminar DIS++` & `Laminar CPM-LK`)**:
  - Statically compiled [Project Laminar](https://github.com/SAOG0721/Laminar) **v0.5.0** (`MPL-2.0`, combined under `GPL-3.0-only` per MPL-2.0 §3.3) and all 27 Shader Model 5.0 (`cs_5_0`) compute shaders directly into `ResolveDlss5.ofx` via `LAMINAR_SDK_ROOT` and `scripts/Compile-LaminarShaders.ps1` (zero extra runtime DLLs beyond `nvngx_dlssnr.dll` `310.9.16.0`, no NVOF hardware or `nvofapi64.dll` requirement).
  - Appended **`Laminar DIS++`** (new default, index `3`) and **`Laminar CPM-LK`** (index `4`) to `Flow Method`, plus indices `2` and `3` on `AF Flow Provider`, with a shared **`Laminar Flow Quality`** (`Fast / Balanced / Quality`, default **`Balanced`**, with `Quality` 1 click away for highest temporal stability) selector — preserving exact 0-based `ChoiceParam` indices for all v0.3–v0.5 saved DaVinci Resolve timelines and Fusion `.setting` compositions.
  - Added single-pass `LaminarFlow` zero-copy D3D11 ↔ D3D12 interop (`ID3D11Device5` on matching adapter LUID, single shared NT-handle current-frame input texture + cached `R16G16_FLOAT` `flowBackwardTexture` mapping, shared `ID3D11Fence` ↔ `ID3D12Fence`, zero `t - 1` reference-frame fetches and zero 2× Laminar warmup runs even across skipped frames/seeks, UI-thread-safe atomic reset and teardown, and D3D11 GPU acceleration on CPU fallback paths), bringing **1-frame instantaneous Scene Cut Detection (SCD)**, **1D periodic anti-shattering**, and **static HUD/title persistence lock**.
- **Magpie Experimental v0.7.2 HDR Scheme B Overhaul**:
  - Replaced v0.5.0's `asinh` HDR curve across `ColorPipeline.cpp`, `NeuralShaders.hlsl`, `AntiFlicker.cpp`, and `TemporalGpu.cpp` (3-way CPU/GPU lockstep) with **HDR Scheme B**: `Log-sRGB` proxy encoding (`EncodeProxyNormalized` / `DecodeProxyNormalized`), white-normalized linear Oklab residual & `3×3` bilateral frequency split (`DetailGuide(c) = c / (1 + |c|)`, adaptive `hiStart = 0.85 .. cbrt(hdrPeakScale)`), `<100%` Catmull-Rom HDR neighborhood min/max anti-ringing clamp, 100%-scale direct linear delta backfill (preserving wide-gamut/negative values), and white-normalized temporal guide `w / (1 + |w|)`.
- **Shader, Compute Pipeline & VRAM Footprint Optimizations**:
  - Eliminated the "15-pow trap" by scaling `Overall Strength` before checking Oklab neutrality, reduced `MapLab` gamut bisection from `24` to `12` iterations, added `10×10` `groupshared` LDS tiling in `PrepareResidual` and `TemporalShader.h` (with center-pixel `(0,0)` early rejection), added a 100%-scale non-diagnostic single-pass direct composite fast path, added the 13th neural shader `CopyMotionTexToBuffer` for the Laminar → `TemporalGpu` full-resolution motion seam, and shared `Feature18Runtime`'s `GpuResourcePool` with `TemporalGpu`.
  - Made CPU staging (`UPLOAD`/`READBACK` + `hostOutputDefault`) and `TemporalGpu`'s dedicated compute queue allocate lazily on demand, reducing dual-instance 4K (`3840×2160`) local VRAM by **`-993 MiB`** (`5,941 → 4,948 MiB`, `4,947.8 MiB` measured via `hw_verify_probe.exe`; `GpuResourcePool` `1,996 → 1,110 MiB`).
  - Standalone RTX 5070 Ti GPU probe (`ResolveDlss5PerformanceProbe.exe --gpu`): at **4K `3840×2160`** reaches **`8.62 ms` (`116.0 FPS`)** on default `Laminar DIS++ Balanced` @ 75% (`10.24 ms` `Quality` @ 75%, `16.00 ms` `Quality` @ 100%, `12.69 ms` `NVOF Balanced` @ 75%, `8.28 / 11.40 ms` `Frequency Split` @ 75%/100%, and **`1.52 ms`** `Pass-Suffix Cache Hit` @ 75%); at **Portrait `2160×2880`** reaches **`6.29 ms` (`159.0 FPS`)** on default `Laminar DIS++ Balanced` @ 75% (`10.13 ms` `Quality` @ 100%, `5.29 / 7.68 ms` `Frequency Split` @ 75%/100%, and **`1.16 ms`** `Pass-Suffix Cache Hit` @ 75%).
- **UI Preset, Live Stability, CUDA Teardown & TDR Auto-Recovery Fixes**:
  - Added an **`Apply Magpie 0.7.2 Preset`** push button under `Color & Tone` (selecting `CC Small FP8`, `Laminar DIS++` **`Balanced`**, `Flow` anti-flicker, and Magpie 0.7.2 protection defaults while keeping individual parameter defaults neutral for backward compatibility).
  - Fixed `stateMutex_` re-entrant self-deadlock on `Apply Magpie 0.7.2 Preset` and legacy `Input Encoding` migration (`ScopedEditBlock` `beginEditBlock`/`endEditBlock` and `setValue` calls moved outside `stateMutex_`, guarded by `eChangeUserEdit` / `eChangeTime`).
  - Split lightweight temporal history invalidation (`historyResetRequested_`) from hard NGX/GPU session rebuilds, preserving both the NGX **Pass-Suffix Cache** and resident Laminar motion vectors across paused Pass 2/3 and post-processing tweaks; enabled **GPU Pass-Suffix Cache** hits while GPU Anti-flicker is active, fixed detail/protection/HDR slider edits not invalidating `TemporalGpu` history during sequential CUDA playback, prevented double-accumulation on repeated `sameFrame` renders, and aligned CPU/GPU NVOF `Performance` (`4×4 / FAST`) unidirectional behavior.
  - Added `CUcontext`-matched deferred CUDA interop cleanup (`g_deferredCudaCleanups` + `cuMemFree` before `cuDestroyExternalMemory` + copy event sync), eliminating the `+380 MiB` UI-thread bridge teardown leak (**`0.0 MiB`** measured, **`0`** D3D12 Debug Layer / GBV errors).
  - Added **multi-instance 4K VRAM & residency hardening** for long DaVinci Resolve timelines: shared `NeuralGpuPipeline` and lazy-initialized `LaminarFlow` on `SharedDeviceSession` (eliminating duplicate per-clip D3D11 devices and compute PSOs), added an active GPU instance LRU residency cap (`kMaxWarmGpuInstances = 2`, keeping single-clip playback and 2-clip cross-dissolves hot while evicting oldest idle clips' NGX/bridge/temporal VRAM cleanly), dynamically scaled `GpuResourcePool` (`2,048–6,144 MiB` via `IDXGIAdapter3::QueryVideoMemoryInfo`) with `trimCompleted()` and post-`Signal` fence stamping (9-instance 4K stress test measured `peakPoolLive = 1,917.8 / 6,144.0 MiB` and `peakVRAM = 6,225.1 MiB` with `0` lease exhaustion and `0` D3D12 Debug Layer errors).
  - Kept `SharedDeviceSession` (NGX Core, `nvngx_dlssnr.dll`, IAT hook, D3D12 device/pool, `NeuralGpuPipeline`, and `LaminarFlow`) alive across resolution, `Model Preset`, scale, and pass-count changes via `releaseFeatureResources()` (cutting switch latency from `~900 ms` to `~75–103 ms`), and added cross-stream GPU-side `cuStreamWaitEvent(stream, copyDoneEvent, 0)` serialization for alternating CUDA streams.
  - Decoupled Resolve UI callbacks (`changedParam`, `changedClip`, `updateRuntimeStatusLabel`, host messages) from render mutexes via lock-free atomic dirty flags and leaf status snapshots; eliminated the GPU-error -> 4K CPU-staging fallback storm (single pressure recovery + 1.5 s cooldown); replaced all unbounded `cuEventSynchronize()` calls with 10 s bounded waits + device-removed bailout; fixed `TemporalGpu` CPU->GPU lease reclamation, `OpticalFlow` NVOF deferred teardown, `AmdFlow::reset() noexcept`, `copyPreviewSource()` bounds checks, `OpenCommandListGuard` exception safety, and `ParallelRows` DLL unload safety (`shutdownParallelRowsPool()` + `drainDeferredCleanupsOnUnload()`).
  - Added D3D12/D3D11 fence `UINT64_MAX` and `GetDeviceRemovedReason()` TDR detection with automatic `SharedDeviceSession` replacement and single-retry recovery (without tearing down newer live NGX sessions or allocating CPU staging on a removed device).
  - Added `docs/licenses/Laminar-MPL-2.0.txt`, updated `scripts/Manage-Install.ps1` for `0.6.0` manifests, and expanded all 9 Release CTest suites (`9/9 PASS`, including 9-instance 4K LRU, multi-stream CUDA, and 6-instance OFX unload/reload contracts).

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
