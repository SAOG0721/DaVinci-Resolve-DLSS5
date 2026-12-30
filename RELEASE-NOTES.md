# Resolve DLSS5 Neural Filter v0.6.0

## 中文

本版全面同步 **Magpie Experimental v0.7.2** 画质与计算着色器优化，并将 **[Project Laminar](https://github.com/SAOG0721/Laminar) v0.5.0**（`Laminar DIS++` 与 `Laminar CPM-LK`）稠密光流引擎直接静态编译内置到 `ResolveDlss5.ofx` 中，带来更快、更省显存的全 GPU 单通零拷贝光流引导、全新的 **HDR Scheme B** 色彩管线，以及一键推荐预设、抗闪烁缓存协同与 TDR 自动恢复。

### 核心更新

- **静态内置 Project Laminar v0.5.0 光流（`Laminar DIS++` 新默认 / `Laminar CPM-LK`）**：
  - 27 个 SM 5.0（`cs_5_0`）计算着色器直接编译进 `ResolveDlss5.ofx` 本体，**除 `nvngx_dlssnr.dll`（`310.9.16.0`）外无需任何额外 DLL**，亦不依赖 NVIDIA OFA 硬件单元或 `nvofapi64.dll`。
  - 通过 **D3D11 ↔ D3D12 NT-Handle 与共享 Fence 单通全 GPU 零拷贝互操作**直出 `R16G16_FLOAT` 像素级运动矢量（同时加速 CUDA 零拷贝与 CPU 回退路径；包括跳帧与时间线拖动均不拉取 `t - 1` 参考帧、不触发 2× Laminar 预热执行），内置 **1 帧瞬时切镜检测（1-Frame SCD）**、**1D 周期性结构防碎裂**与**静态字幕/HUD 零漂移锁定**，提供 `Fast / Balanced / Quality` 三档质量（默认 **`Balanced`**，最高时域稳定档 `Quality` 一键可切）。
  - **100% 旧工程向后兼容**：新增光流选项以末尾追加方式加入 `Flow Method`（索引 `3`、`4`）与 `AF Flow Provider`（索引 `2`、`3`），已保存的 **v0.3–v0.5** DaVinci Resolve 工程与 Fusion `.setting` 合成保持原有选项索引不变。
- **Magpie 0.7.2 HDR Scheme B 色彩管线重制**：
  - 以 **Log-sRGB 代理编码 + 参考白归一化线性空间 Oklab 残差与频域分离 + `<100%` Catmull-Rom 高光邻域防振铃夹紧 + 100% 比例直接线性回填 + 白点归一化时域引导 `w/(1+|w|)`** 替代旧版 `asinh` HDR 曲线，消除 HDR 高光色带、偏色及 8-bit 时域引导高光裁切，同时完整保留广色域与负值信号。
- **计算着色器提速与 `-993 MiB` 显存精简**：
  - 修复仅调节 `Overall Strength` 时误入完整 Oklab 幂运算的“15-pow 陷阱”，`MapLab` 色域二分由 `24` 次精简至 `12` 次，`PrepareResidual` 与 `TemporalShader` 引入 `10×10` `groupshared` LDS 分块共享内存（含时域中心像素早退），新增 100% 比例单通直出合成快路径，并让 `TemporalGpu` 共享主 `GpuResourcePool`。
  - CPU 中转缓冲（`UPLOAD`/`READBACK` 与 `hostOutputDefault`）及 `TemporalGpu` 计算队列改为按需延迟分配，双实例 4K 本地显存占用降低 **`-993 MiB`**（`5,941 → 4,948 MiB`，`GpuResourcePool` 由 `1,996 → 1,110 MiB`）；配合 `CUcontext` 匹配的延迟 CUDA 资源回收，彻底消除 UI 线程销毁桥接时的 `+380 MiB` 显存泄漏（实测 **`0.0 MiB`**）。
- **交互体验、缓存保留与运行时稳定性修复**：
  - `Color & Tone` 分组新增 **`Apply Magpie 0.7.2 Preset`** 一键推荐预设按钮（载入 `CC Small FP8` + `Laminar DIS++ Balanced` + `Flow` 抗闪烁及喜鹊保护曲线；默认滑块仍保持中性值以兼容既有工程），并修复预设写入与旧版 `Input Encoding` 迁移时的 `stateMutex_` 重入死锁（`beginEditBlock`/`endEditBlock` 外置无锁化）。
  - 拆分轻量时域历史重置与底层会话重建，暂停调参（含修改细节保护与 Pass 2/3 参数）时完整保留 NGX **Pass-Suffix Cache**，且**开启 GPU 抗闪烁时同样命中缓存**；修复顺序播放调参未刷新 `TemporalGpu` 历史及 CPU/GPU NVOF `Performance` 档单向行为差异。
- **多片段 4K 显存治理与全链路防卡死加固**：
  - 将 `NeuralGpuPipeline` 与按需延迟初始化的 `LaminarFlow` 上移到 `SharedDeviceSession` 全局共享（避免多片段重复创建 D3D11 设备与着色器管线），新增**活跃实例 LRU 显存上限（保活最近 2 个热实例，兼顾单片段与双片段叠化，自动秒级回收其余空闲片段的 NGX/桥接/抗闪烁显存）**，并按真实显存动态扩展 `GpuResourcePool` 上限（`2,048–6,144 MiB`），9 实例 4K 并发压测峰值池占用仅 `1,917.8 / 6,144 MiB`、零租约耗尽。
  - 分辨率与 `Model Preset` 切换时通过 `releaseFeatureResources()` 保留 NGX Core、`nvngx_dlssnr.dll`、IAT Hook 与共享会话（切预设/代理分辨率耗时从 `~900 ms` 降至 `~75–103 ms`）；为交替多 CUDA Stream 补齐 GPU 侧 `cuStreamWaitEvent` 围栏串行化。
  - UI 参数回调与渲染锁全面无锁原子解耦，消除 GPU 异常触发的 4K CPU 同步回退风暴（压力自愈 + 1.5s 冷却），全部 CUDA 事件等待改为 10s 有界超时 + 设备丢失早退，修复 `TemporalGpu` 租约滞留、`OpticalFlow` NVOF 跨线程释放、`AmdFlow::reset()` 异常安全、围栏后置盖章与 `ParallelRows` `DllMain` 卸载锁风险，并支持 `UINT64_MAX` / `GetDeviceRemovedReason()` TDR 自动恢复。

### RTX 5070 Ti 独立 GPU 管线探针基准（`3840×2160` & `2160×2880`）

> 说明：以下为独立 GPU 管线诊断探针（`ResolveDlss5PerformanceProbe.exe --gpu`，CUDA-D3D12 零拷贝）在 **RTX 5070 Ti** 上的实测吞吐，反映插件纯 GPU 管线耗时，**区别于 DaVinci Resolve 宿主 GUI 解码与时间线调度下的实时回放及 Deliver 导出帧率**。

#### 4K `3840×2160`（`--gpu`，`75%` = `2880×1620`）

| 场景（`3840×2160`） | v0.6.0 实测 | 吞吐 (FPS) | 说明 |
| :--- | :---: | :---: | --- |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75%（新默认）** | **8.62 ms** | **116.0 FPS** | 前后向一致性校验 + 单通零拷贝 |
| **`Laminar DIS++ Quality` + DLSSNR @ 75%** | **10.24 ms** | **97.7 FPS** | `L1` 精细层精修（一键切换最高稳定性） |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%**（全分辨率） | **16.00 ms** | **62.5 FPS** | 4K 全分辨率推理 + `L1` 精修光流 |
| **`NVOF Balanced` + DLSSNR @ 75%** | **12.69 ms** | **78.8 FPS** | NVIDIA 硬件光流 `4×4 / MEDIUM` |
| **Frequency Split（No Flow）@ 75% / 100%** | **8.28 / 11.40 ms** | **120.8 / 87.7 FPS** | `10×10` LDS 分块 + 100% 单通直出 |
| **暂停同帧调参（Pass-Suffix Cache Hit @ 75%）** | **1.52 ms** | **657.9 FPS** | 开启 GPU 抗闪烁与后处理调参时同样命中 |

#### Portrait `2160×2880`（`--gpu`，`75%` = `1620×2160`）

| 场景（`2160×2880`） | v0.5.0 基准 | v0.6.0 实测 | 吞吐 (FPS) |
| :--- | :---: | :---: | :---: |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75%（新默认）** | *10.27 ms（旧默认 NVOF Bal）* | **6.29 ms** | **159.0 FPS** |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%**（全分辨率） | *14.99 ms（旧默认 NVOF Bal）* | **10.13 ms** | **98.7 FPS** |
| **Frequency Split（No Flow）@ 75% / 100%** | 5.75 ms / — | **5.29 / 7.68 ms** | **189.0 / 130.2 FPS** |
| **暂停同帧调参（Pass-Suffix Cache Hit @ 75%）** | 1.48 ms | **1.16 ms** | **862.1 FPS** |

- **多实例 4K 显存与硬件验证（`3840×2160`）**：双实例本地显存 **`4,947.8 MiB`**（降低 **`-993 MiB`**，`5,941 → 4,948 MiB`）；9 实例 4K LRU 并发压测峰值池占用 **`1,917.8 / 6,144.0 MiB`**、峰值总显存 **`6,225.1 MiB`**，UI 线程 CUDA 桥接销毁泄漏 **`0.0 MiB`**（原 `+380 MiB`），9/9 CTest 全通过且 D3D12 Debug Layer **`0` 报错**。

### 下载与安装

下载 **`ResolveDLSS5-0.6.0-win64.zip`**，完整解压并关闭 DaVinci Resolve 后：
- **推荐**：直接双击运行 **`Install.cmd`**（卸载双击 **`Uninstall.cmd`**）。
- **手动**：将 `ResolveDlss5.ofx.bundle` 整个目录复制到 `C:\Program Files\Common Files\OFX\Plugins\`。

> 插件源码基于 **GNU GPL v3（GPL-3.0-only）** 发布；静态内置的 Project Laminar v0.5.0（`MPL-2.0`）依 MPL-2.0 §3.3 合并在 GPL-3.0-only 下分发，全部第三方许可文本随包附带于 `Contents/licenses/`。

---

## English

**v0.6.0** syncs **Magpie Experimental v0.7.2**'s **HDR Scheme B** pipeline and compute-shader optimizations while statically integrating **[Project Laminar](https://github.com/SAOG0721/Laminar) v0.5.0** (`Laminar DIS++` & `Laminar CPM-LK`) dense optical flow directly into `ResolveDlss5.ofx`, along with major VRAM reductions, Pass-Suffix Cache preservation, and TDR auto-recovery.

### Highlights

- **Built-in Project Laminar v0.5.0 Optical Flow (`Laminar DIS++` Default & `Laminar CPM-LK`)**:
  - Compiles all 27 SM 5.0 (`cs_5_0`) compute shaders directly into `ResolveDlss5.ofx` — **no extra DLL is required beyond `nvngx_dlssnr.dll` (`310.9.16.0`)**, with zero NVOF hardware or `nvofapi64.dll` dependency.
  - Runs via **single-pass zero-copy D3D11 ↔ D3D12 NT-handle & shared-fence interop** (accelerating both CUDA zero-copy and CPU fallback paths while eliminating `t - 1` reference-frame fetches and 2× Laminar warmup runs on skipped frames/seeks), featuring `Fast / Balanced / Quality` (**`Balanced` default**, with `Quality` 1 click away for highest temporal stability), **1-frame instantaneous Scene Cut Detection (SCD)**, **1D periodic anti-shattering**, and **static HUD/title zero-drift lock**.
  - **Seamless v0.3–v0.5 Project Compatibility**: Appends Laminar options at indices `3` and `4` on `Flow Method` (and `2`, `3` on `AF Flow Provider`) so existing saved Resolve timelines and Fusion `.setting` files keep their exact choice indices.
- **Magpie 0.7.2 HDR Scheme B Overhaul**:
  - Replaces the v0.5.0 `asinh` HDR curve with **Log-sRGB proxy encoding + white-normalized linear Oklab residual & frequency split + `<100%` Catmull-Rom HDR min/max anti-ringing + 100% direct linear backfill + white-normalized temporal guide `w/(1+|w|)`**, eliminating highlight banding/hue shifts and 8-bit guide clipping while preserving wide-gamut values.
- **Shader Speedups & `-993 MiB` Dual-4K VRAM Reduction**:
  - Fixes the "15-pow trap" (bypassing Oklab round-trips when only `Overall Strength` is adjusted), reduces `MapLab` gamut bisection from `24 → 12` iterations, adds `10×10` `groupshared` LDS tiling in `PrepareResidual` and `TemporalShader` (with center-pixel early reject), adds a 100%-scale single-pass direct composite fast path, and shares `Feature18Runtime`'s `GpuResourcePool` with `TemporalGpu`.
  - Allocates CPU staging buffers (`UPLOAD`/`READBACK` + `hostOutputDefault`) and `TemporalGpu`'s compute queue lazily on demand, cutting dual-4K local VRAM by **`-993 MiB`** (`5,941 → 4,948 MiB`; `GpuResourcePool` `1,996 → 1,110 MiB`), and defers UI-thread CUDA interop teardown onto the owning `CUcontext` to eliminate the `+380 MiB` teardown leak (**`0.0 MiB`** measured).
- **UI Preset, Pass-Cache Preservation & TDR Auto-Recovery**:
  - Adds **`Apply Magpie 0.7.2 Preset`** under `Color & Tone` (applying `CC Small FP8` + `Laminar DIS++` **`Balanced`** + `Flow` anti-flicker + Magpie 0.7.2 protection tuning while keeping individual slider defaults neutral), and fixes the `stateMutex_` re-entrant deadlock on preset edits and legacy encoding migration (`beginEditBlock`/`endEditBlock` outside lock).
  - Splits lightweight temporal history reset from hard session rebuild (preserving the NGX **Pass-Suffix Cache** across paused Pass 2/3 & post-processing tweaks), enables **GPU Pass-Suffix Cache** hits when GPU Anti-flicker is active, fixes detail/protection/HDR slider edits not invalidating `TemporalGpu` history, and aligns CPU/GPU NVOF `Performance` unidirectional behavior.
- **Multi-Clip 4K VRAM Governance & Hang/Deadlock Hardening**:
  - Shares `NeuralGpuPipeline` and lazy-initialized `LaminarFlow` on `SharedDeviceSession`, adds a **2-instance active GPU LRU residency cap** (`kMaxWarmGpuInstances = 2`, keeping single clips and 2-clip transitions hot while evicting idle timeline instances cleanly), and dynamically scales `GpuResourcePool` (`2,048–6,144 MiB` via `QueryVideoMemoryInfo`) — 9-instance 4K stress testing peaks at `1,917.8 / 6,144.0 MiB` pooled (`6,225.1 MiB` total VRAM) with `0` lease exhaustion.
  - Preserves NGX Core, `nvngx_dlssnr.dll`, IAT hook, and `SharedDeviceSession` across resolution/`Model Preset` switches via `releaseFeatureResources()` (`~900 ms → ~75–103 ms`), and serializes alternating CUDA streams via GPU-side `cuStreamWaitEvent`.
  - Decouples UI parameter callbacks from render locks via lock-free atomic flags, eliminates GPU-error -> 4K CPU fallback storms (single pressure recovery + 1.5 s cooldown), replaces unbounded `cuEventSynchronize()` with 10 s bounded waits, stamps GPU fences strictly post-`Signal`, hardens `TemporalGpu`/`OpticalFlow`/`AmdFlow`/`ParallelRows` teardown and `UINT64_MAX` TDR auto-recovery.

### Standalone RTX 5070 Ti GPU Probe Benchmarks (`3840×2160` & `2160×2880`)

> Note: Measured via the standalone GPU pipeline probe (`ResolveDlss5PerformanceProbe.exe --gpu`, CUDA-D3D12 zero-copy) on an **RTX 5070 Ti** — reflecting standalone GPU pipeline throughput, **distinct from live DaVinci Resolve GUI playback and Deliver export frame rates**.

#### 4K `3840×2160` (`--gpu`, `75%` = `2880×1620`)

| Scenario (`3840×2160`) | v0.6.0 Probe | Throughput (FPS) | Notes |
| :--- | :---: | :---: | --- |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75% (New Default)** | **8.62 ms** | **116.0 FPS** | Forward-backward consistency + single-pass zero-copy |
| **`Laminar DIS++ Quality` + DLSSNR @ 75%** | **10.24 ms** | **97.7 FPS** | Finest `L1` refinement (1 click away for highest stability) |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%** (full-res) | **16.00 ms** | **62.5 FPS** | Full 4K neural inference + `L1` optical flow |
| **`NVOF Balanced` + DLSSNR @ 75%** | **12.69 ms** | **78.8 FPS** | NVIDIA hardware optical flow (`4×4 / MEDIUM`) |
| **Frequency Split (No Flow) @ 75% / 100%** | **8.28 / 11.40 ms** | **120.8 / 87.7 FPS** | `10×10` LDS tiling + 100% direct composite |
| **Paused Tweak (Pass-Suffix Cache Hit @ 75%)** | **1.52 ms** | **657.9 FPS** | Active even with GPU Anti-flicker & post-processing edits |

#### Portrait `2160×2880` (`--gpu`, `75%` = `1620×2160`)

| Scenario (`2160×2880`) | v0.5.0 Baseline | v0.6.0 Probe | Throughput (FPS) |
| :--- | :---: | :---: | :---: |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75% (New Default)** | *10.27 ms (old default NVOF Bal)* | **6.29 ms** | **159.0 FPS** |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%** (full-res) | *14.99 ms (old default NVOF Bal)* | **10.13 ms** | **98.7 FPS** |
| **Frequency Split (No Flow) @ 75% / 100%** | 5.75 ms / — | **5.29 / 7.68 ms** | **189.0 / 130.2 FPS** |
| **Paused Tweak (Pass-Suffix Cache Hit @ 75%)** | 1.48 ms | **1.16 ms** | **862.1 FPS** |

- **Multi-Instance 4K VRAM & Stability (`3840×2160`)**: **`4,947.8 MiB`** dual-instance local VRAM (**`-993 MiB`**, `5,941 → 4,948 MiB`); 9-instance 4K LRU peak pool **`1,917.8 / 6,144.0 MiB`** (**`6,225.1 MiB`** total VRAM), **`0.0 MiB`** UI-thread CUDA bridge teardown leak (was `+380 MiB`), 9/9 CTest passing, and **`0`** D3D12 Debug Layer errors.

### Download & Install

Download **`ResolveDLSS5-0.6.0-win64.zip`**, extract completely, and close DaVinci Resolve:
- **Recommended**: Double-click **`Install.cmd`** (double-click **`Uninstall.cmd`** to remove).
- **Manual**: Copy `ResolveDlss5.ofx.bundle` into `C:\Program Files\Common Files\OFX\Plugins\`.

> Plugin source is licensed under **GNU GPL v3 (GPL-3.0-only)**, with statically compiled Project Laminar v0.5.0 (`MPL-2.0`) combined under GPL-3.0-only pursuant to MPL-2.0 §3.3. All third-party license texts are bundled under `Contents/licenses/`.
