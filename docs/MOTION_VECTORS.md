# Motion vectors / 光流与外部运动

适用于 **0.5.0**。相关参数集中在 **Motion & Anti-flicker** 分组中。

## 内部光流

**Flow Method** 提供 `None`、`AMD FidelityFX`、`NVIDIA Optical Flow`（默认）。`None` 使用零运动并继续 NR 处理；`AMD FidelityFX` 提供 `Performance`（半分辨率）与 `Quality`（全分辨率）。

| NVIDIA Flow Quality | 网格 / 档位 | 用途 |
| --- | --- | --- |
| Performance | 4×4 / FAST | 单向 + Cost 置信度，优先速度 |
| **Balanced（默认）** | 4×4 / MEDIUM | 双向一致性 + 硬件 Cost 置信度（对齐 Magpie 0.6.14） |
| Quality | 4×4 / SLOW | 双向一致性 + 硬件 Cost，更高精度 |
| High Quality | 2×2 / MEDIUM | 更细 2×2 运动网格 |
| Highest Quality | 2×2 / SLOW | 最细 2×2 网格与最高精度估算 |

在 DaVinci Resolve **CUDA** 模式下，`NVIDIA Optical Flow` 直接在 Resolve 的 CUDA 流上异步执行（`nvOFSetIOCudaStreams`），并在 GPU 上完成双向一致性与 Cost 稠密化（`DensifyNvofToMotion`）；连续顺序播放与 Deliver 导出时通过双缓冲 ping-pong 复用上一帧显存代理，无需重复拉取或编码参考帧。

所有 NR Pass 共用同一份运动场；开启抗闪烁时自动复用。NR `Flow Method = None` 时，抗闪烁的 **AF Flow Provider** 可独立选择 AMD 或 NVIDIA 光流。详见 [Anti-flicker](ANTI_FLICKER.md)。

## Fusion 外部运动

在 **Fusion** 页面将运动图连接到 **`MotionVectors`** 输入，开启 **`External MV (Fusion)`**（该组控件在 Edit / Color 页面自动隐藏）。内部光流方法与质量控件在外部模式下自动隐藏，关闭后恢复。

输入格式：
- float RGBA，尺寸、图像边界和像素宽高比与 Source 一致。
- 当前帧到前一帧的运动，默认 `R = X`、`G = Y`，以源像素为单位，X 向右、Y 向下为正。
- `MV X/Y Channel` 选择分量通道；`MV Units` 支持 `Pixels` 与 `Normalized UV`；`Positive Y Up` 与 `MV Scale X/Y` 调整方向与倍率。

## English

Applies to **v0.5.0** under **Motion & Anti-flicker**. **Flow Method** offers `None`, `AMD FidelityFX`, and `NVIDIA Optical Flow` (default). NVIDIA Flow Quality defaults to **`Balanced` (`4×4 / MEDIUM`)** with bidirectional consistency and hardware cost confidence matching Magpie 0.6.14.

In DaVinci Resolve **CUDA** mode, NVIDIA Optical Flow runs **100% asynchronously on GPU** (`nvOFSetIOCudaStreams` + GPU `DensifyNvofToMotion` + ping-pong VRAM proxy reuse across sequential playback and Deliver export) with zero CPU pixel copies.

In **Fusion**, connect a float RGBA current-to-previous motion image to **`MotionVectors`** and enable **`External MV (Fusion)`** (automatically hidden on Edit/Color pages). Configure channel mapping (`MV X/Y Channel`), units (`Pixels` / `Normalized UV`), vertical sign (`Positive Y Up`), and `MV Scale X/Y` as needed.
