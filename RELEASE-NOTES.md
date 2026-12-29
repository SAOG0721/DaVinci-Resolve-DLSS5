# Resolve DLSS5 Neural Filter v0.6.0

## 中文

本版全面同步 **Magpie Experimental v0.7.2** 画质与计算着色器优化，并将 **[Project Laminar](https://github.com/SAOG0721/Laminar) v0.5.0**（`Laminar DIS++` 与 `Laminar CPM-LK`）稠密光流引擎直接静态编译内置到 `ResolveDlss5.ofx` 中，带来更快、更稳的全 GPU 零拷贝光流引导、全新的 **HDR Scheme B** 色彩管线，以及一键推荐预设与抗闪烁缓存协同。

### 核心更新

- **静态内置 Project Laminar v0.5.0 光流（`Laminar DIS++` 新默认 / `Laminar CPM-LK`）**：
  - 19 个 SM 5.0（`cs_5_0`）计算着色器直接编译进 `ResolveDlss5.ofx` 本体，**除 `nvngx_dlssnr.dll`（`310.9.16.0`）外无需任何额外 DLL**，亦不依赖 NVIDIA OFA 硬件单元或 `nvofapi64.dll`。
  - 通过 **D3D11 ↔ D3D12 NT-Handle 与共享 Fence 全 GPU 零拷贝互操作**直出 `R16G16_FLOAT` 像素级运动矢量（同时加速 CUDA 零拷贝与 CPU 回退路径，连续帧单次执行无需重复拉取参考帧），内置 **1 帧瞬时切镜检测（1-Frame SCD）**、**1D 周期性结构防碎裂**与**静态字幕/HUD 零漂移锁定**，提供 `Fast / Balanced / Quality`（默认 `Quality`）三档质量。
  - **100% 旧工程向后兼容**：新增光流选项以末尾追加方式加入 `Flow Method`（索引 `3`、`4`）与 `AF Flow Provider`（索引 `2`、`3`），已保存的 **v0.3–v0.5** DaVinci Resolve 工程与 Fusion `.setting` 合成保持原有选项索引不变。
- **Magpie 0.7.2 HDR Scheme B 色彩管线重制**：
  - 以 **Log-sRGB 代理编码 + 参考白归一化线性空间 Oklab 残差与频域分离 + `<100%` Catmull-Rom 高光邻域防振铃夹紧 + 100% 比例直接线性回填 + 白点归一化时域引导 `w/(1+|w|)`** 替代旧版 `asinh` HDR 曲线，消除 HDR 高光色带、偏色及 8-bit 时域引导高光裁切，同时完整保留广色域与负值信号。
- **计算着色器与零拷贝管线深度提速**：
  - 修复仅调节 `Overall Strength` 时误入完整 Oklab 幂运算的“15-pow 陷阱”，`MapLab` 色域二分由 `24` 次精简至 `12` 次，`PrepareResidual` 与 `TemporalShader` 引入 `10×10` `groupshared` LDS 分块共享内存（含时域中心像素早退），新增 100% 比例单通直出合成快路径，并让 `TemporalGpu` 共享主 `GpuResourcePool`。
- **交互体验与一致性修复**：
  - `Color & Tone` 分组新增 **`Apply Magpie 0.7.2 Preset`** 一键推荐预设按钮（默认滑块仍保持中性值以兼容既有工程）。
  - **GPU Pass-Suffix Cache 现已支持与 GPU 抗闪烁同时生效**；修复调节细节/保护/HDR 滑块时未同步重置 GPU `TemporalGpu` 历史的问题，以及 CPU/GPU NVOF `Performance` 档单向一致性差异。

### RTX 5070 Ti 独立 GPU 管线探针基准（`2160×2880`）

> 说明：以下为独立 GPU 管线诊断探针（`ResolveDlss5PerformanceProbe.exe 2160 2880 --gpu`）在 **RTX 5070 Ti** 上的实测吞吐，反映插件纯 GPU 零拷贝管线耗时（区别于 DaVinci Resolve 宿主解码与时间线调度下的实时回放帧率）。

| 场景（`2160×2880`，`75%` = `1620×2160`） | v0.5.0 基准 | v0.6.0 实测 | 吞吐 (FPS) |
| :--- | :---: | :---: | :---: |
| **`Laminar DIS++ Fast` + DLSSNR @ 75%** | — | **5.99 ms** | **167.0 FPS** |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75%** | — | **6.31 ms** | **158.5 FPS** |
| **`Laminar DIS++ Quality` + DLSSNR @ 75%（新默认）** | *10.27 ms（旧默认 NVOF Bal）* | **6.97 ms** | **143.5 FPS** |
| **`Laminar CPM-LK Quality` + DLSSNR @ 75%** | — | **7.35 ms** | **136.1 FPS** |
| **`NVOF Balanced` + DLSSNR @ 75%** | 10.27 ms | **8.35 ms** | **119.8 FPS** |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%**（全分辨率） | *14.99 ms（旧默认 NVOF Bal）* | **10.09 ms** | **99.2 FPS** |
| **`NVOF Balanced` + DLSSNR @ 100%**（全分辨率） | 14.99 ms | **13.25 ms** | **75.5 FPS** |
| **HDR PQ（Scheme B，Flow=None）@ 75%** | — | **5.33 ms** | **187.8 FPS** |
| **SDR Frequency Split（Flow=None）@ 75% / 100%** | 5.75 ms / — | **5.23 / 7.47 ms** | **191.0 / 133.9 FPS** |
| **暂停同帧调参（GPU Pass-Suffix 缓存命中 @ 75%）** | 1.48 ms | **1.16 ms** | **859.5 FPS** |

### 下载与安装

下载 **`ResolveDLSS5-0.6.0-win64.zip`**，完整解压并关闭 DaVinci Resolve 后：
- **推荐**：直接双击运行 **`Install.cmd`**（卸载双击 **`Uninstall.cmd`**）。
- **手动**：将 `ResolveDlss5.ofx.bundle` 整个目录复制到 `C:\Program Files\Common Files\OFX\Plugins\`。

> 插件源码基于 **GNU GPL v3（GPL-3.0-only）** 发布；静态内置的 Project Laminar v0.5.0（`MPL-2.0`）依 MPL-2.0 §3.3 合并在 GPL-3.0-only 下分发，全部第三方许可文本随包附带于 `Contents/licenses/`。

---

## English

**v0.6.0** syncs **Magpie Experimental v0.7.2**'s **HDR Scheme B** pipeline and compute-shader optimizations while statically integrating **[Project Laminar](https://github.com/SAOG0721/Laminar) v0.5.0** (`Laminar DIS++` & `Laminar CPM-LK`) dense optical flow directly into `ResolveDlss5.ofx`.

### Highlights

- **Built-in Project Laminar v0.5.0 Optical Flow (`Laminar DIS++` Default & `Laminar CPM-LK`)**:
  - Compiles all 19 SM 5.0 (`cs_5_0`) compute shaders directly into `ResolveDlss5.ofx` — **no extra DLL is required beyond `nvngx_dlssnr.dll` (`310.9.16.0`)**, with zero NVOF hardware or `nvofapi64.dll` dependency.
  - Runs via **zero-copy D3D11 ↔ D3D12 NT-handle & shared-fence interop** (accelerating both CUDA zero-copy and CPU fallback paths with single-pass sequential frame reuse), featuring `Fast / Balanced / Quality` (`Quality` default), **1-frame instantaneous Scene Cut Detection (SCD)**, **1D periodic anti-shattering**, and **static HUD/title zero-drift lock**.
  - **Seamless v0.3–v0.5 Project Compatibility**: Appends Laminar options at indices `3` and `4` on `Flow Method` (and `2`, `3` on `AF Flow Provider`) so existing saved Resolve timelines and Fusion `.setting` files keep their exact choice indices.
- **Magpie 0.7.2 HDR Scheme B Overhaul**:
  - Replaces the v0.5.0 `asinh` HDR curve with **Log-sRGB proxy encoding + white-normalized linear Oklab residual & frequency split + `<100%` Catmull-Rom HDR min/max anti-ringing + 100% direct linear backfill + white-normalized temporal guide `w/(1+|w|)`**, eliminating highlight banding/hue shifts and 8-bit guide clipping while preserving wide-gamut values.
- **Shader & Pipeline Speedups**:
  - Fixes the "15-pow trap" (bypassing Oklab round-trips when only `Overall Strength` is adjusted), reduces `MapLab` gamut bisection from `24 → 12` iterations, adds `10×10` `groupshared` LDS tiling in `PrepareResidual` and `TemporalShader` (with center-pixel early reject), adds a 100%-scale single-pass direct composite fast path, and shares `Feature18Runtime`'s `GpuResourcePool` with `TemporalGpu`.
- **UI Preset, AF Pass-Cache & Consistency Fixes**:
  - Adds **`Apply Magpie 0.7.2 Preset`** under `Color & Tone` (keeping individual slider defaults neutral for saved-project compatibility).
  - Enables **GPU Pass-Suffix Cache** hits when GPU Anti-flicker is active, fixes detail/protection/HDR slider edits not invalidating GPU `TemporalGpu` history, and aligns CPU/GPU NVOF `Performance` unidirectional behavior.

### Standalone RTX 5070 Ti GPU Probe Benchmarks (`2160×2880`)

> Note: Measured via the standalone GPU pipeline probe (`ResolveDlss5PerformanceProbe.exe 2160 2880 --gpu`) on an **RTX 5070 Ti** (standalone GPU zero-copy pipeline throughput, distinct from live DaVinci Resolve host playback/Deliver frame rates).

| Scenario (`2160×2880`, `75%` = `1620×2160`) | v0.5.0 Baseline | v0.6.0 Probe | Throughput (FPS) |
| :--- | :---: | :---: | :---: |
| **`Laminar DIS++ Fast` + DLSSNR @ 75%** | — | **5.99 ms** | **167.0 FPS** |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75%** | — | **6.31 ms** | **158.5 FPS** |
| **`Laminar DIS++ Quality` + DLSSNR @ 75% (New Default)** | *10.27 ms (old default NVOF Bal)* | **6.97 ms** | **143.5 FPS** |
| **`Laminar CPM-LK Quality` + DLSSNR @ 75%** | — | **7.35 ms** | **136.1 FPS** |
| **`NVOF Balanced` + DLSSNR @ 75%** | 10.27 ms | **8.35 ms** | **119.8 FPS** |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%** (full-res) | *14.99 ms (old default NVOF Bal)* | **10.09 ms** | **99.2 FPS** |
| **`NVOF Balanced` + DLSSNR @ 100%** (full-res) | 14.99 ms | **13.25 ms** | **75.5 FPS** |
| **HDR PQ (Scheme B, Flow=None) @ 75%** | — | **5.33 ms** | **187.8 FPS** |
| **SDR Frequency Split (Flow=None) @ 75% / 100%** | 5.75 ms / — | **5.23 / 7.47 ms** | **191.0 / 133.9 FPS** |
| **Paused Tweak (GPU Pass-Suffix Cache Hit @ 75%)** | 1.48 ms | **1.16 ms** | **859.5 FPS** |

### Download & Install

Download **`ResolveDLSS5-0.6.0-win64.zip`**, extract completely, and close DaVinci Resolve:
- **Recommended**: Double-click **`Install.cmd`** (double-click **`Uninstall.cmd`** to remove).
- **Manual**: Copy `ResolveDlss5.ofx.bundle` into `C:\Program Files\Common Files\OFX\Plugins\`.

> Plugin source is licensed under **GNU GPL v3 (GPL-3.0-only)**, with statically compiled Project Laminar v0.5.0 (`MPL-2.0`) combined under GPL-3.0-only pursuant to MPL-2.0 §3.3. All third-party license texts are bundled under `Contents/licenses/`.
