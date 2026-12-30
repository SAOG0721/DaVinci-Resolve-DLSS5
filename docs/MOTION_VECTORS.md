# Motion vectors / 光流与外部运动

适用于 **0.6.0**。相关参数集中在 **Motion & Anti-flicker** 分组中。

## 内部光流

**Flow Method**（`nrOpticalFlowMethod`）按 0 起始索引提供以下 5 种模式：

| Choice 索引 | Flow Method | 说明 |
| :---: | --- | --- |
| `0` | `None` | 使用显式零运动并继续 NR 处理 |
| `1` | `AMD FidelityFX` | AMD FSR3 光流，提供 `Performance`（半分辨率）与 `Quality`（全分辨率，默认） |
| `2` | `NVIDIA Optical Flow` | NVIDIA 硬件光流（动态加载系统 `nvofapi64.dll`），提供 5 档质量 |
| `3` | **`Laminar DIS++`（0.6.0 新默认）** | Project Laminar v0.5.0 分层 CDDC + 亚像素 Census + 逆组合 Gauss-Newton 稠密光流 |
| `4` | **`Laminar CPM-LK`** | Project Laminar v0.5.0 5×5 分裂窗口 PatchMatch / Jump-Flood 传播 + 逆组合 Lucas-Kanade，适合细小物体与剧烈边界运动 |

> **工程向后兼容说明（v0.4 / v0.5）**：`Laminar DIS++`（索引 `3`）与 `Laminar CPM-LK`（索引 `4`）采用**末尾追加**方式加入 **Flow Method**（在 **AF Flow Provider** 中同样末尾追加为索引 `2` 与 `3`，保留 `0 = AMD FidelityFX`、`1 = NVIDIA Optical Flow`）。已保存的 **v0.4 / v0.5** DaVinci Resolve 时间线工程、预设与 Fusion `.setting` 合成会原样保持其原有的序列化选项索引，不会发生档位偏移；新建插件实例与 **`Apply Magpie 0.7.2 Preset`** 一键预设均默认使用 **`Laminar DIS++`（`Balanced`）**（最高时域稳定档 `Quality` 一键可切）。

### Project Laminar v0.5.0（`Laminar DIS++` / `Laminar CPM-LK`）

Laminar v0.5.0（MPL-2.0）连同 19 个 Shader Model 5.0（`cs_5_0`）计算着色器已直接静态编译进 `ResolveDlss5.ofx`，无需额外外部 DLL，也不依赖 NVIDIA OFA 硬件单元或 `nvofapi64.dll`。两种求解器共用 **Laminar Flow Quality** 三档预设：

| Laminar Flow Quality | 用途 |
| --- | --- |
| `Fast` | 最低延迟单向金字塔求解，优先实时预览吞吐 |
| **`Balanced`（默认）** | 前后向一致性校验 + 空洞填充，兼顾速度与遮挡鲁棒性（新建实例与 `Apply Magpie 0.7.2 Preset` 默认档） |
| `Quality` | 精细至 `L1` 层精修，一键切换即可获得针对 DLSSNR 的最高时域稳定性 |

Laminar 在 Resolve 流水线中的关键特性：
- **D3D11 ↔ D3D12 单通全 GPU 零拷贝互操作**：在同一 DXGI 适配器 LUID 上通过单张当前帧 NT-Handle 共享输入纹理（`D3D12_HEAP_FLAG_SHARED` / `SHARED_NTHANDLE`）与共享 `ID3D11Fence` ↔ `ID3D12Fence`（`D3D12_RESOURCE_STATE_COMMON` 状态交接）直接输出全分辨率 `R16G16_FLOAT` `CurrentToPrevious` 像素单位运动场（`MVScale = (1, 1)`），直连 NGX `DLSSNR.MVec`，无 CPU 像素回读与间距拷贝开销；连续播放、Deliver 导出及时间线跳帧/拖动均采用**单通执行**，无需拉取 `t - 1` 参考帧或双倍预热（首帧、跳转或重置帧自动注入当前帧并输出零运动）。
- **1 帧瞬时切镜检测（1-Frame SCD）与重复帧零锁定**：硬切镜头当帧自动清零运动矢量并重置光流内部历史，静止/抽帧重复画面精确锁定零运动。
- **1D 周期性结构防碎裂（1D Periodic Anti-Shattering）**：多尺度测地线条纹传播与相位校验 `V ≈ P` 周期保护，抑制楼梯、百叶窗、栅栏与条纹衣物上的周期性假运动破碎。
- **静态 HUD / 字幕零漂移锁定（Static HUD Lock）**：跨帧持久追踪静止字幕、角标与 UI 叠加层，避免背景运动拖拽静止文字边缘。

### NVIDIA Optical Flow

| NVIDIA Flow Quality | 网格 / 档位 | 用途 |
| --- | --- | --- |
| Performance | 4×4 / FAST | 单向 + Cost 置信度，优先速度（GPU 与 CPU 路径行为一致） |
| **Balanced（NVIDIA 默认）** | 4×4 / MEDIUM | 双向一致性 + 硬件 Cost 置信度 |
| Quality | 4×4 / SLOW | 双向一致性 + 硬件 Cost，更高精度 |
| High Quality | 2×2 / MEDIUM | 更细 2×2 运动网格 |
| Highest Quality | 2×2 / SLOW | 最细 2×2 网格与最高精度估算 |

在 DaVinci Resolve **CUDA** 模式下，`NVIDIA Optical Flow` 直接在 Resolve 的 CUDA 流上异步执行（`nvOFSetIOCudaStreams`），并在 GPU 上完成双向一致性与 Cost 稠密化（`DensifyNvofToMotion`）；连续顺序播放与 Deliver 导出时通过双缓冲 ping-pong 复用上一帧显存代理，无需重复拉取或编码参考帧。

所有 NR Pass 共用同一份运动场；开启抗闪烁时自动复用。NR `Flow Method = None` 时，抗闪烁的 **AF Flow Provider** 可独立选择 `AMD FidelityFX`、`NVIDIA Optical Flow`、`Laminar DIS++` 或 `Laminar CPM-LK`。详见 [Anti-flicker](ANTI_FLICKER.md)。

## Fusion 外部运动

在 **Fusion** 页面将运动图连接到 **`MotionVectors`** 输入，开启 **`External MV (Fusion)`**（该组控件在 Edit / Color 页面自动隐藏）。内部光流方法与质量控件在外部模式下自动隐藏，关闭后恢复。

输入格式：
- float RGBA，尺寸、图像边界和像素宽高比与 Source 一致。
- 当前帧到前一帧的运动，默认 `R = X`、`G = Y`，以源像素为单位，X 向右、Y 向下为正。
- `MV X/Y Channel` 选择分量通道；`MV Units` 支持 `Pixels` 与 `Normalized UV`；`Positive Y Up` 与 `MV Scale X/Y` 调整方向与倍率。

## English

Applies to **v0.6.0** under **Motion & Anti-flicker**. **Flow Method** offers `0 = None`, `1 = AMD FidelityFX`, `2 = NVIDIA Optical Flow`, **`3 = Laminar DIS++` (new default)**, and **`4 = Laminar CPM-LK`**. Because Laminar modes are appended after existing indices (`3` and `4` on **Flow Method**; `2` and `3` on **AF Flow Provider**), **v0.4 and v0.5 saved DaVinci Resolve projects and Fusion `.setting` files preserve their exact choice indices** without shifting.

**Laminar DIS++** and **Laminar CPM-LK** (Project Laminar v0.5.0, statically compiled into `ResolveDlss5.ofx` with 19 embedded SM 5.0 shaders) share **Laminar Flow Quality** (`Fast`, **`Balanced` [default]**, `Quality` — also selected by **`Apply Magpie 0.7.2 Preset`**, with `Quality` 1 click away for highest temporal stability) and run via **single-pass D3D11 ↔ D3D12 NT-handle & shared-fence zero-copy interop** (eliminating `t - 1` reference-frame fetches and 2× warmup executions even on skipped frames/seeks), emitting native `R16G16_FLOAT` `CurrentToPrevious` pixel-unit motion vectors (`MVScale = (1, 1)`) directly for NGX `DLSSNR.MVec`. Both backends include **1-frame instantaneous Scene Cut Detection (SCD)**, **1D periodic anti-shattering**, and **static HUD/title persistence lock**.

**NVIDIA Optical Flow** (`Balanced` `4×4 / MEDIUM` default when selected) continues to run 100% asynchronously on Resolve's CUDA stream (`nvOFSetIOCudaStreams` + GPU `DensifyNvofToMotion` + ping-pong VRAM proxy reuse). In **Fusion**, connect a float RGBA current-to-previous motion image to **`MotionVectors`** and enable **`External MV (Fusion)`** (hidden on Edit/Color pages), configuring `MV X/Y Channel`, `MV Units` (`Pixels` / `Normalized UV`), `Positive Y Up`, and `MV Scale X/Y` as needed.
