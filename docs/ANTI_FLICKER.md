# Anti-flicker / 时域抗闪烁

适用于 **0.6.0**。

在 **Motion & Anti-flicker** 分组选择 **Anti-flicker** 模式，用于稳定各次 NR 与细节／保护控制完成后的总修正。默认 **Off**。

| Mode | 用途 |
| --- | --- |
| Off | 使用当前帧的修正 |
| Static | 在原图稳定区域累积修正；适合固定机位和静止区域 |
| Flow | 使用当前到前一帧的运动，对齐并累积历史修正 |
| Flow+ | 分别稳定修正的持续性与幅度，反向修正时平滑衰减支撑 |
| Low Frequency | 对低频修正进行时域重建，保留当前帧的高频细节补偿 |

**AF Strength** 控制抗闪烁贡献，范围 `0–1`，默认 `1.0`。**AF Response (ms)** 调节修正幅度的累积时长，默认 `80 ms`：较小值更快跟随当前帧，较大值保留更多历史贡献。设置 `AF Strength = 0` 或启用任意 **Residual Diagnostic** 诊断视图时会自动旁路抗闪烁。

**Frame Rate Override** 默认为 `0`，自动使用有效宿主帧率。Fusion 中如宿主省略帧率元数据，可填写合成或媒体的实际 FPS，确保 `AF Response (ms)` 按媒体时间工作。

流水线为：各次 NR → 细节与保护（含 HDR Scheme B）→ Anti-flicker → Output Mix／Output View。
- **全 GPU 零拷贝执行**：在 DaVinci Resolve **CUDA** 模式下，全画面 `Static / Flow / Flow+ / Low Frequency`（搭配 `None`、`Laminar DIS++`、`Laminar CPM-LK` 或 `NVIDIA Optical Flow`）均通过 **全 GPU 零拷贝**（`PrepareTemporalInput` + Laminar 路径 `CopyMotionTexToBuffer` + `10×10` LDS 分块加速 `TemporalGpu::recordGpu` + `ApplyOutputView`）在 D3D12 命令流水线内完成，无 CPU 回读。
- **HDR Scheme B 白点归一化时域引导（White-Normalized Temporal Guide）**：在 HDR 输入编码（`Rec.2020 PQ`、`Rec.2020 HLG`、`Linear Rec.709`、`Linear Rec.2020`）下，时域块匹配引导图采用以参考白（`1.0 == Reference White`）归一化的 Reinhard 压缩 `Guide(workingLinear) = workingLinear / (1.0 + abs(workingLinear))`，避免超过参考白的 HDR 镜面高光与霓虹灯在 8-bit 引导缓冲中硬裁切到 `1.0`，保证高光区域的跨帧补丁校验与遮挡拒绝精度（GPU 与 CPU 参考路径完全一致）。

## 运动来源

开启 Fusion **External MV (Fusion)** 时，NR 与抗闪烁共用 Fusion **MotionVectors**。详见 [MotionVectors 设置](MOTION_VECTORS.md)。

内部光流开启时，所有 NR Pass 与抗闪烁共用同一份运动。NR 的 **Flow Method** 为 **None** 且抗闪烁为 `Flow / Flow+ / Low Frequency` 时，**AF Flow Provider**（`nrTemporalFlowMethod`）提供以下独立选择（保留 v0.4 / v0.5 原有 `0`、`1` 索引并追加 Laminar 选项）：
- `0`: `AMD FidelityFX`
- `1`: `NVIDIA Optical Flow`
- `2`: **`Laminar DIS++`**
- `3`: **`Laminar CPM-LK`**

| 设置组合 | 运动处理 |
| --- | --- |
| NR None + Off／Static | 当前帧处理，使用零运动 |
| NR None + Flow／Flow+／Low Frequency | 按 AF Flow Provider（AMD／NVIDIA／Laminar DIS++／Laminar CPM-LK）估算相邻帧运动 |
| NR Laminar DIS++／Laminar CPM-LK／NVIDIA／AMD + 任意启用模式 | 复用 NR 的运动场 |
| External MV (Fusion) | 使用输入运动图 |

## 播放、缓存与调参一致性

- **顺序播放与时间跳转**：顺序播放按媒体时间累积；跳转、倒放、输入或上游参数变化时自动重置历史；**Reset History** 会同时清除 NR、Pass 缓存、光流与抗闪烁历史。
- **开启抗闪烁时兼容 GPU Pass-Suffix Cache**：在 **0.6.0** 中，开启 Anti-flicker 不再禁用 GPU Pass-Suffix Cache。暂停在同一帧微调 NR 之后的细节、Oklab 保护、高低频或抗闪烁参数时，可直接命中已缓存的 NGX 神经网络推理结果，仅重跑轻量后处理与时域着色器，无需重复执行整轮 NGX Pass。
- **细节滑块历史失效修复（Detail-Slider History Invalidation Fix）**：修复了 0.5.0 中 CUDA 零拷贝路径下调整 `Overall Strength`、`Color & Tone`、`Protection & Frequency` 或 `HDR Strength` 等后处理滑块时未同步失效 GPU `TemporalGpu` 历史的不对称问题。现在修改任意上游残差/细节控制项都会同时重置 GPU 与 CPU 抗闪烁历史，杜绝旧参数下的残差混入后续播放帧。

## English

Applies to **v0.6.0**. Under **Motion & Anti-flicker**, choose `Off`, `Static`, `Flow`, `Flow+`, or `Low Frequency` (default `Off`). **AF Strength** blends temporal stabilization (`0–1`, default `1.0`); **AF Response (ms)** controls amplitude memory (default `80 ms`); **Frame Rate Override** (`0` = automatic host media FPS) lets Fusion compositions specify an explicit FPS when needed. Active **Residual Diagnostic** views automatically bypass anti-flicker.

When NR **Flow Method** is `None` and Anti-flicker uses motion (`Flow / Flow+ / Low Frequency`), **AF Flow Provider** independently offers `0 = AMD FidelityFX`, `1 = NVIDIA Optical Flow`, **`2 = Laminar DIS++`**, and **`3 = Laminar CPM-LK`** (preserving v0.4/v0.5 choice indices). In DaVinci Resolve **CUDA** mode, full-frame anti-flicker with `None`, `Laminar DIS++`, `Laminar CPM-LK`, or `NVIDIA Optical Flow` executes **100% zero-copy on GPU** (`PrepareTemporalInput` + `CopyMotionTexToBuffer` for Laminar + `10×10` LDS-tiled `TemporalGpu::recordGpu` + `ApplyOutputView`) with no CPU readback.

Key **v0.6.0** temporal upgrades:
- **HDR Scheme B White-Normalized Temporal Guide**: HDR encodings compress the patch-matching guide via `Guide(workingLinear) = workingLinear / (1.0 + abs(workingLinear))` (`1.0 == Reference White`), preventing HDR highlights above reference white from clipping to `1.0` in the 8-bit guide buffer.
- **GPU Pass-Suffix Cache Compatibility**: GPU Pass-Suffix caching stays active even when Anti-flicker is enabled, so paused tweaks to post-NR detail, Oklab protection, frequency, or AF controls reuse cached NGX neural outputs instead of re-evaluating NGX passes.
- **Detail-Slider History Invalidation Fix**: Editing any upstream post-NR detail, tone, Oklab protection, frequency, or HDR strength slider now consistently invalidates GPU `TemporalGpu` history alongside CPU `AntiFlicker` history, preventing stale pre-tweak residuals from bleeding across sequential playback.
