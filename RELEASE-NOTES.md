# Resolve DLSS5 Neural Filter v0.5.0

## 中文

本版是一次架构级重制：全面同步 **Magpie Experimental 0.6.14** 算法与 **DLSSNR `310.9.16.0`** 运行库，重构 DaVinci Resolve 参数面板并新增 Viewer 可拖拽分屏，将整个渲染、光流与抗闪烁管线彻底升级为 **CUDA ↔ D3D12 全 GPU 零拷贝**，并推出双击一键安装/卸载工具链。

### 核心更新

- **全 GPU 零拷贝管线（预览与导出最高提速 20×）**：
  - 将 Host↔Proxy 编解码、Lanczos2 降采样、Oklab/频域/保护、Catmull-Rom 残差升采样、合成与对比视图全部迁移至 D3D12 Compute 着色器（`NeuralShaders.hlsl`）。
  - 新增 `CUDA ↔ D3D12` 共享显存与信号量零拷贝桥接（LUID 校验、全程异步无 `cuCtxSynchronize()`），并将 **NVIDIA Optical Flow**（GPU 原生异步 `nvOFSetIOCudaStreams` + GPU 稠密化 + 连续帧 ping-pong 代理复用）与 **Anti-flicker**（GPU 原生 `TemporalGpu::recordGpu`）全部并入零拷贝闭环。
  - 新增 **GPU Pass-Suffix 缓存**：暂停调节强度、色彩、保护、分屏或混合比例时直接跳过编码、NVOF 与全部 NGX 推理。
  - 修复 Resolve 编辑页拖出特效时的 CUDA 指针崩溃与实例销毁时 `nvcuda.dll` 上下文卸载崩溃；将默认 NVOF 质量对齐 Magpie 0.6.14 设为 `Balanced (4/MEDIUM)`。

  | `2160×2880` 竖屏 4K 实测（RTX 5070 Ti） | 优化前（Resolve 实测） | v0.5.0 GPU 零拷贝 | 提速 |
  | :--- | :---: | :---: | :---: |
  | **NVOF Balanced + DLSSNR @ 75%**（连续播放/导出） | ~211 ms（4.7 FPS） | **10.27 ms（~97 FPS）** | **~20.5×** |
  | **NVOF Balanced + DLSSNR @ 100%**（全分辨率） | >240 ms | **14.99 ms（~67 FPS）** | **~16×** |
  | **Flow=None + DLSSNR @ 75%** | — | **5.75 ms（~174 FPS）** | — |
  | **暂停同帧调参（GPU Pass-Suffix 缓存命中）** | ~65.7 ms（15 FPS） | **1.48 ms（~675 FPS）** | **~44×** |

- **同步 Magpie Experimental 0.6.14 & DLSSNR `310.9.16.0`**：
  - 内置 `310.9.16.0` 社区兼容运行库（与 Magpie 0.6.14 同源，支持 RTX 40/50 及自定义替换 RTX 50 原版），并在 `Runtime Status` 显示实际运行库版本与后端状态。
  - 新增全局 `Model Preset`（`Automatic / HT / CC Small FP8`）、`Midtone` 中间调、`Chroma Protection` 全域色度保护、先频域后 Oklab 的残差顺序、8 种残差诊断视图（开启时自动旁路抗闪烁）、`Flow+` 反向平滑支撑重置、`Inference Scale (%)`（25–100%）手动推理缩放、双向 NVOF + 硬件 Cost 置信度过滤及有界 D3D12 Fence 超时保护。
- **DaVinci Resolve 滤镜界面重构 & 交互式分屏**：
  - 重构为 **顶部 4 项快速栏**（`Input Encoding`、`Model Preset`、`Overall Strength`、`Output Mix`）+ **6 个清晰分组**（`Color & Tone`、`Protection & Frequency`、`Neural Passes & Scale`、条件显示 `HDR Reference`、合并 `Motion & Anti-flicker`、`Compare & Diagnostics`）。
  - 去除重复 sRGB 选项与冗余 `Advanced` 勾选，统一 Pass 1–3 参数顺序（`Skin Structure` 默认 `0.00`），Edit/Color 页自动隐藏 Fusion 专属外部运动参数，并静默保留 v0.3/v0.4 旧工程兼容字段。
  - 新增 `OFX::OverlayInteract` 交互式 Viewer 分屏拖拽线（启用 `Split View` 时可直接在监视器拖动）。
- **全新一键安装 / 卸载与双模式说明**：
  - 分发包内置 **`Install.cmd`** 与 **`Uninstall.cmd`**（自动检测 Resolve 进程、自动弹窗 UAC 提权、覆盖前自动备份并生成 `receipt.json` 回退收据，支持拖拽自定义 `nvngx_dlssnr.dll` 到 `Install.cmd` 安装），同时保留直接复制 `ResolveDlss5.ofx.bundle` 手动安装方式。

### 下载与安装

下载 **`ResolveDLSS5-0.5.0-win64.zip`**，完整解压并关闭 DaVinci Resolve 后：
- **推荐**：直接双击运行 **`Install.cmd`**（卸载双击 **`Uninstall.cmd`**）。
- **手动**：将 `ResolveDlss5.ofx.bundle` 整个目录复制到 `C:\Program Files\Common Files\OFX\Plugins\`。

> 本项目源码自 v0.5.0 起对齐 Magpie Experimental 调整为 **GNU GPL v3（GPL-3.0-only）** 开源协议，第三方组件许可随包附带。

---

## English

This release is a major overhaul bringing **Magpie Experimental 0.6.14** parity, **DLSSNR `310.9.16.0`**, a redesigned DaVinci Resolve Inspector with an interactive Split View overlay, a **full zero-copy CUDA ↔ D3D12 GPU pipeline** (including GPU-native NVOF and GPU anti-flicker), and a one-click installer/uninstaller.

### Highlights

- **Full GPU Zero-Copy Pipeline (up to 20× faster playback & export)**:
  - Moves host-to-proxy encoding, Lanczos2 downsampling, Oklab/frequency/protection controls, Catmull-Rom residual upsampling, compositing, and output views onto unified D3D12 Compute shaders (`NeuralShaders.hlsl`).
  - Bridges Resolve's CUDA memory directly to D3D12 via shared external memory/semaphores (LUID verified, zero `cuCtxSynchronize()`), executing **GPU-native async NVOF** (`nvOFSetIOCudaStreams` + GPU densification + sequential ping-pong proxy reuse) and **GPU-native Anti-flicker** (`TemporalGpu::recordGpu`) with zero CPU pixel copies.
  - Adds **GPU Pass-Suffix Caching** so paused tweaks to Strength, Color, Protection, Mix, or Split View skip proxy encoding, NVOF, and all NGX passes (`~1.48 ms` at `2160×2880`).
  - Fixes a CUDA device-pointer crash when dragging the effect onto clips in Resolve Edit and an `nvcuda.dll` teardown crash on non-CUDA UI threads; aligns default NVOF quality to `Balanced (4/MEDIUM)`.

  | `2160×2880` Benchmark (RTX 5070 Ti) | Before (Resolve log) | v0.5.0 GPU Zero-Copy | Speedup |
  | :--- | :---: | :---: | :---: |
  | **NVOF Balanced + DLSSNR @ 75%** (sequential) | ~211 ms (4.7 FPS) | **10.27 ms (~97 FPS)** | **~20.5×** |
  | **NVOF Balanced + DLSSNR @ 100%** (full-res) | >240 ms | **14.99 ms (~67 FPS)** | **~16×** |
  | **Flow=None + DLSSNR @ 75%** | — | **5.75 ms (~174 FPS)** | — |
  | **Paused same-frame tweak (GPU pass cache hit)** | ~65.7 ms (15 FPS) | **1.48 ms (~675 FPS)** | **~44×** |

- **Magpie Experimental 0.6.14 Parity & DLSSNR `310.9.16.0`**:
  - Bundles the `310.9.16.0` community runtime (same build as Magpie 0.6.14; also supports swapping in the NVIDIA original RTX 50 build) and displays the active DLL version and backend in `Runtime Status`.
  - Adds global `Model Preset` (`Automatic / HT / CC Small FP8`), `Midtone`, `Chroma Protection`, frequency-before-Oklab ordering, 8 residual diagnostic views (auto-bypassing anti-flicker), Flow+ smooth support reset, manual `Inference Scale (%)` (25–100%), bidirectional NVOF with hardware cost confidence, and bounded D3D12 fence waits.
- **Redesigned Inspector & Interactive Split Overlay**:
  - Reorganized into a 4-control top quick bar + 6 focused groups with conditional `HDR Reference`, hidden Fusion-only `External MV` on Edit/Color pages, unified Pass 1–3 layout (`Skin Structure` defaulting to `0.00`), hidden v0.3/v0.4 project-compatibility parameters, and a draggable `Split View` wipe bar in the Resolve Viewer.
- **One-Click Installer / Uninstaller**:
  - Bundles **`Install.cmd`** and **`Uninstall.cmd`** (checks Resolve process, auto-elevates via UAC, backs up previous bundles with a `receipt.json`, supports dragging a custom `nvngx_dlssnr.dll` onto `Install.cmd`), while preserving direct manual copying of `ResolveDlss5.ofx.bundle`.

### Download & Install

Download **`ResolveDLSS5-0.5.0-win64.zip`**, extract completely, and close DaVinci Resolve:
- **Recommended**: Double-click **`Install.cmd`** (double-click **`Uninstall.cmd`** to remove).
- **Manual**: Copy `ResolveDlss5.ofx.bundle` into `C:\Program Files\Common Files\OFX\Plugins\`.

> Starting with v0.5.0, plugin source is licensed under **GNU GPL v3 (GPL-3.0-only)** to align with Magpie Experimental. Third-party licenses are bundled inside the package.
