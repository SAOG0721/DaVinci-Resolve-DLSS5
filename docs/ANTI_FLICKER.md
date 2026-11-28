# Anti-flicker / 时域抗闪烁

适用于 **0.5.0**。

在 **Motion & Anti-flicker** 分组选择 **Anti-flicker** 模式，用于稳定各次 NR 与细节／保护控制完成后的总修正。默认 **Off**。

| Mode | 用途 |
| --- | --- |
| Off | 使用当前帧的修正 |
| Static | 在原图稳定区域累积修正；适合固定机位和静止区域 |
| Flow | 使用当前到前一帧的运动，对齐并累积历史修正 |
| Flow+ | 分别稳定修正的持续性与幅度，反向修正时平滑衰减支撑（同步 Magpie 0.6.14） |
| Low Frequency | 对低频修正进行时域重建，保留当前帧的高频细节补偿 |

**AF Strength** 控制抗闪烁贡献，范围 `0–1`，默认 `1.0`。**AF Response (ms)** 调节修正幅度的累积时长，默认 `80 ms`：较小值更快跟随当前帧，较大值保留更多历史贡献。设置 `AF Strength = 0` 或启用任意 **Residual Diagnostic** 诊断视图时会自动旁路抗闪烁。

**Frame Rate Override** 默认为 `0`，自动使用有效宿主帧率。Fusion 中如宿主省略帧率元数据，可填写合成或媒体的实际 FPS，确保 `AF Response (ms)` 按媒体时间工作。

流水线为：各次 NR → 细节与保护 → Anti-flicker → Output Mix／Output View。在 DaVinci Resolve **CUDA** 模式下，全画面 `Static / Flow / Flow+ / Low Frequency`（搭配 `None` 或 `NVIDIA Optical Flow`）均通过 **全 GPU 零拷贝**（`PrepareTemporalInput` + `TemporalGpu::recordGpu` + `ApplyOutputView`）在单条 D3D12 命令列表内完成，无 CPU 回读。

## 运动来源

开启 Fusion **External MV (Fusion)** 时，NR 与抗闪烁共用 Fusion **MotionVectors**。详见 [MotionVectors 设置](MOTION_VECTORS.md)。

内部光流开启时，所有 NR Pass 与抗闪烁共用同一份运动。NR 的 **Flow Method** 为 **None** 且抗闪烁为 `Flow / Flow+ / Low Frequency` 时，**AF Flow Provider** 提供 `AMD FidelityFX`／`NVIDIA Optical Flow` 独立选择。

| 设置组合 | 运动处理 |
| --- | --- |
| NR None + Off／Static | 当前帧处理，使用零运动 |
| NR None + Flow／Flow+／Low Frequency | 按 AF Flow Provider 估算相邻帧运动 |
| NR AMD／NVIDIA + 任意启用模式 | 复用 NR 的运动场 |
| External MV (Fusion) | 使用输入运动图 |

## 播放与调参

顺序播放按媒体时间累积；跳转、倒放、输入或相关处理参数变化时自动重置历史；**Reset History** 会同时清除 NR、Pass 缓存、光流与抗闪烁历史。

## English

Applies to **v0.5.0**. Under **Motion & Anti-flicker**, choose `Off`, `Static`, `Flow`, `Flow+` (with Magpie 0.6.14 opposite-sign smooth support reset), or `Low Frequency` (default `Off`). **AF Strength** blends temporal stabilization (`0–1`, default `1.0`); **AF Response (ms)** controls amplitude memory (default `80 ms`). Active **Residual Diagnostic** views automatically bypass anti-flicker.

In DaVinci Resolve **CUDA** mode, full-frame anti-flicker with `None` or `NVIDIA Optical Flow` executes **100% zero-copy on GPU** (`PrepareTemporalInput` + `TemporalGpu::recordGpu` + `ApplyOutputView`) inside the same D3D12 command list with no CPU readback. **Frame Rate Override** (`0` = automatic host media FPS) lets Fusion compositions specify an explicit FPS when needed.
