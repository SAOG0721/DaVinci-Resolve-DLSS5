<div align="center">

# Resolve DLSS5 Neural Filter

将 **DLSSNR** 神经画质增强带入 DaVinci Resolve OpenFX 工作流，支持全 GPU 零拷贝加速、SDR/HDR 色彩管线与光流时域稳定。

[![Release](https://img.shields.io/github/v/release/SAOG0721/DaVinci-Resolve-DLSS5?label=Release&color=2ea44f)](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases/latest)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078d4)](#运行环境)
[![Host](https://img.shields.io/badge/DaVinci%20Resolve-OpenFX%20%C2%B7%20CUDA-302E31)](#运行环境)
[![License](https://img.shields.io/badge/License-GPL--3.0-blue)](LICENSE)
[![Origin](https://img.shields.io/badge/Based%20on-Magpie%20Experimental-purple)](https://github.com/SAOG0721/Magpie)

[English](README_EN.md) · [下载 Release](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases) · [安装与卸载](#安装与卸载) · [快速上手](#快速上手) · [更新日志](RELEASE-NOTES.md) · [问题反馈](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/issues)

</div>

> 本插件是 [Magpie Experimental（大力喜鹊）](https://github.com/SAOG0721/Magpie) 作者开发的衍生 OpenFX 滤镜，将喜鹊 0.6.14 的 DLSSNR 神经画质增强、Oklab 色彩与保护控制、推理比例缩放、双向 NVOF 光流与抗闪烁带入 DaVinci Resolve。本软件为非官方研究项目，与 Blackmagic Design 或 NVIDIA 无隶属或背书关系。

---

## 核心特性

- **全 GPU 零拷贝管线（CUDA ↔ D3D12）**：Resolve CUDA 显存直通 D3D12 Compute 与 DLSSNR 推理，连同 GPU 原生异步 NVOF 光流、GPU 抗闪烁与 GPU Pass-Suffix 缓存全程零 CPU 像素拷贝；在 RTX 5070 Ti 实测 `2160×2880 @ 75%` 开启 NVOF Balanced 约 **`10.3 ms/帧`**（`~97 FPS`），暂停同帧调参命中缓存仅 **`1.5 ms`**。
- **Magpie 0.6.14 同源画质算法**：支持 1–3 层独立串联 NR、`Automatic / HT / CC Small FP8` 模型预设、`25%–100%` 手动推理比例（Lanczos2 降采样 + Catmull-Rom 残差升采样），以及完整的 Oklab 色彩与保护（明度、中间调、色度、暗部/亮部贡献、色相/全域色度/暗部/亮部保护、过修正抑制、低/高频残差分离）与 8 种残差诊断视图。
- **SDR / HDR 全色彩工作流**：支持 `sRGB`、`Rec.709 (Gamma 2.4)`、`Rec.2020 PQ`、`Rec.2020 HLG`、`Linear Rec.709`、`Linear Rec.2020`（选择 HDR 空间自动展开 `HDR Reference` 参考亮度控制），完整保留源 Alpha 与预乘 Alpha。
- **光流引导与时域抗闪烁**：内置异步 **NVIDIA Optical Flow**（双向一致性 + 硬件 Cost 置信度，默认 `Balanced`）、**AMD FidelityFX** 光流与 Fusion 外部 **`MotionVectors`** 输入，并提供 5 种抗闪烁模式（`Off / Static / Flow / Flow+ / Low Frequency`）。
- **全新分组界面与交互式分屏**：重构为顶部 4 项快速调节栏 + 6 个逻辑分组，支持在 Resolve Viewer 中直接拖拽分屏参考线（`Split View`），并静默保留 v0.3/v0.4 旧工程兼容参数；分发包内置 `310.9.16.0` 社区兼容运行库，支持 **双击一键安装/卸载** 或 **手动复制安装**。

---

## 运行环境

- **系统与宿主**：Windows 10 / 11 x64；DaVinci Resolve 20 及以上（建议在 Resolve 偏好设置中启用 **CUDA** GPU 处理模式，以获得全 GPU 零拷贝加速）。
- **显卡与驱动**：支持 DLSSNR 的 NVIDIA RTX 显卡（推荐 RTX 40 / 50 系列）及最新 NVIDIA 驱动。
- **功能边界**：仅执行同分辨率神经画质增强，不包含超分辨率（Super Resolution）或插帧（Frame Generation）。

---

## 安装与卸载

从 [Releases](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases) 下载最新版 **`ResolveDLSS5-x.x.x-win64.zip`** 并**完整解压**，安装或卸载前请先**关闭 DaVinci Resolve**。

### 方式一：脚本一键安装 / 卸载（推荐）

1. 完整解压 ZIP 后，直接双击运行目录中的 **`Install.cmd`**。
2. 脚本会自动校验插件与运行库完整性、检查 Resolve 是否已关闭，并在写入系统 OFX 目录时自动弹出管理员授权（UAC）；覆盖旧版本前会自动备份至 `%LOCALAPPDATA%\ResolveDlss5\Backups` 并生成回退收据 `receipt.json`。
3. **卸载**：关闭 DaVinci Resolve 后双击运行 **`Uninstall.cmd`**，仅移除 `ResolveDlss5.ofx.bundle`，不影响 Resolve 本身及其他 OFX 插件。

### 方式二：手动复制安装

1. 完整解压下载的 ZIP 包并关闭 DaVinci Resolve。
2. 将解压出的 **`ResolveDlss5.ofx.bundle`** 整个文件夹复制到系统 OpenFX 插件目录：
   ```text
   C:\Program Files\Common Files\OFX\Plugins\
   ```
3. 启动 DaVinci Resolve 即可使用；卸载时直接删除该 `ResolveDlss5.ofx.bundle` 文件夹即可。

> 请保持 `ResolveDlss5.ofx.bundle` 内部目录结构，不要将 `nvngx_dlssnr.dll` 复制到 DaVinci Resolve 安装目录或覆盖系统/游戏中的 NGX DLL。

<details>
<summary>展开查看：安装后的目录结构</summary>

```text
C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle\
└── Contents\
    ├── LICENSE
    ├── THIRD_PARTY_NOTICES.md
    ├── package.json
    ├── licenses\
    │   ├── AMD-FidelityFX-MIT.txt
    │   ├── NVIDIA-OpticalFlow-MIT.txt
    │   ├── NVIDIA-RTX-SDK.txt
    │   └── OFX-Support-Library-BSD-3-Clause.txt
    └── Win64\
        ├── ResolveDlss5.ofx            # OpenFX 插件主模块
        └── runtime\
            └── nvngx_dlssnr.dll        # 内置 310.9.16.0 社区兼容运行库
```

</details>

<details>
<summary>展开查看：版本回退与 RTX 50 切换 NVIDIA 原版运行库</summary>

- **一键回退旧版本**：`Install.cmd` 覆盖旧版前会在 `%LOCALAPPDATA%\ResolveDlss5\Backups\<时间戳>\` 保存旧插件与 `receipt.json`。如需回退，关闭 Resolve 后在管理员 PowerShell 中运行解压包内的：
  ```powershell
  .\installer\Restore.ps1 -Receipt "<receipt.json 路径>" -Apply
  ```
- **切换自定义 / RTX 50 原版 `nvngx_dlssnr.dll`**：默认随包附带与 Magpie 0.6.14 同源的 `310.9.16.0` 社区兼容版。如果你持有 RTX 50 NVIDIA 原版或其他兼容版本，可直接将该 DLL 文件**拖到 `Install.cmd` 图标上**自动校验并安装，或在手动安装后直接替换 `ResolveDlss5.ofx.bundle\Contents\Win64\runtime\nvngx_dlssnr.dll`。

</details>

---

## 快速上手

1. 启动 DaVinci Resolve，在 **Edit / Color / Fusion** 页面的效果库中展开 **OpenFX → DLSS Experimental**，将 **DLSS Neural Video Experimental** 拖放到片段或节点上。
2. 先在顶部快速栏确认 **Input Encoding** 与素材色彩空间一致，再在 **Compare & Diagnostics** 中将 **Output View** 设为 **Split View**——此时 Viewer 中会出现可拖拽分屏线，可直观对比前后效果并调节 **Overall Strength**、**Output Mix** 与 **Color & Tone**。
3. **4K / 高分辨率预览提速建议**：
   - 在 **Neural Passes & Scale** 中将 **Inference Scale (%)** 调整为 **`50%–75%`**，画质损失极小而推理耗时显著降低；
   - 将 **Model Preset** 切换为 **`CC Small FP8 (Fast)`** 可进一步降低显存与推理耗时；
   - 若素材镜头较稳、不需要运动矢量引导，可在 **Motion & Anti-flicker** 中将 **Flow Method** 设为 **`None`**。

| 界面区域 | 包含的核心参数 |
| --- | --- |
| **顶部快速栏** | `Input Encoding`（6 种 SDR/HDR 空间）、`Model Preset`、`Overall Strength`、`Output Mix` |
| **Color & Tone** | `Chroma Strength`、`Lightness`、`Midtone`、`Shadow / Darkening`、`Highlight / Brightening` |
| **Protection & Frequency** | `Chroma / Hue / Shadow / Highlight Protection`、`Overcorrection Limit`、`Low / High Frequency` |
| **Neural Passes & Scale** | `Pass Count`（1–3 层）、`Inference Scale (%)`（25–100%）、各层 `Style / Intensity / Local Tone / Structure / Skin / Auto Mask / UI Correction` |
| **HDR Reference** | 选择 PQ / HLG / Linear 时自动显示：`Reference White`、`Peak Luminance`、`Paper-White Scale`、`HDR Strength` |
| **Motion & Anti-flicker** | `Flow Method`（None / AMD / NVIDIA）、光流质量、Fusion 专属 `External MV`、5 种 `Anti-flicker` 模式与强度/响应时间/帧率覆写 |
| **Compare & Diagnostics** | `Output View`（含可拖拽 `Split View`）、`Residual Diagnostic`（8 种诊断视图）、`Premultiplied Alpha`、`Runtime Status`、`Enable NR`、`Reset History` |

<details>
<summary>展开查看：进阶文档与 Fusion 外部运动矢量</summary>

- **时域抗闪烁参数说明**：详见 [docs/ANTI_FLICKER.md](docs/ANTI_FLICKER.md)。
- **光流与 Fusion 外部 `MotionVectors` 输入说明**：详见 [docs/MOTION_VECTORS.md](docs/MOTION_VECTORS.md)。

</details>

---

## 常见问题与反馈

- **效果库里找不到 `DLSS Neural Video Experimental`？**
  - 确认已安装到 `C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle\Contents\Win64\ResolveDlss5.ofx`，解压时没有多嵌套一层 `0.5.0` 目录，并已完全重启 DaVinci Resolve。
- **预览很卡或怀疑未走全 GPU 零拷贝？**
  - 在 Resolve `Preferences → System → Memory and GPU` 中确认 GPU 处理模式为 **CUDA**（而非 OpenCL / CPU）。
  - 打开运行日志 `%LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log`，正常零拷贝渲染会记录 `CUDA-D3D12 zero-copy render ms: ... nvof=gpu`。
- **遇到报错或效果异常？**
  - 前往 [Issues](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/issues) 提交反馈，并附上 `%LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log`、Resolve 版本、显卡型号、驱动版本与复现步骤。

---

## 源码构建与许可证

- **构建文档**：依赖配置、CMake Presets、9 组 CTest 与性能探针命令见 [docs/BUILDING.md](docs/BUILDING.md)。
- **安装说明（压缩包同步版）**：见 [docs/RELEASE_INSTALL.md](docs/RELEASE_INSTALL.md)。
- **开源许可与二进制边界**：插件源码以 **GNU GPL v3（GPL-3.0-only）** 发布（见 [LICENSE](LICENSE)），Git 源码树与源码归档不含任何 DLL/SDK；第三方组件许可与随附社区运行库边界见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
