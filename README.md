<div align="center">

# Resolve DLSS5 Neural Filter

将 **DLSSNR** 神经画质增强带入 DaVinci Resolve OpenFX 工作流，支持全 GPU 零拷贝加速、Project Laminar 光流、HDR Scheme B 色彩管线与时域抗闪烁。

[![Release](https://img.shields.io/github/v/release/SAOG0721/DaVinci-Resolve-DLSS5?label=Release&color=2ea44f)](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases/latest)
[![Platform](https://img.shields.io/badge/Platform-Windows%20x64-0078d4)](#运行环境)
[![Host](https://img.shields.io/badge/DaVinci%20Resolve-OpenFX%20%C2%B7%20CUDA-302E31)](#运行环境)
[![License](https://img.shields.io/badge/License-GPL--3.0-blue)](LICENSE)
[![Origin](https://img.shields.io/badge/Based%20on-Magpie%20Experimental%200.7.2-purple)](https://github.com/SAOG0721/Magpie)

[English](README_EN.md) · [下载 Release](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases) · [安装与卸载](#安装与卸载) · [快速上手](#快速上手) · [更新日志](RELEASE-NOTES.md) · [问题反馈](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/issues)

</div>

> 本插件是 [Magpie Experimental（大力喜鹊）](https://github.com/SAOG0721/Magpie) 与 [Project Laminar](https://github.com/SAOG0721/Laminar) 作者开发的衍生 OpenFX 滤镜，在 **v0.6.0** 中全面同步喜鹊 **0.7.2** 的 **HDR Scheme B** 色彩管线与着色器加速，并直接内置 **Project Laminar v0.5.0**（`DIS++` / `CPM-LK`）稠密光流引擎。本软件为非官方研究项目，与 Blackmagic Design 或 NVIDIA 无隶属或背书关系。

---

## 核心特性

- **静态内置 Project Laminar v0.5.0 光流（`DIS++` / `CPM-LK`）**：将 27 个 SM 5.0 计算着色器直接编译进 `ResolveDlss5.ofx`（除 `nvngx_dlssnr.dll` 外无需任何额外 DLL，不依赖硬件 OFA 或 `nvofapi64.dll`）。默认启用 **`Laminar DIS++`（`Balanced`）**（最高时域稳定档 `Quality` 一键可切），通过 **D3D11 ↔ D3D12 共享 Fence 单通零拷贝互操作**同时加速 CUDA 零拷贝与 CPU 回退路径（跳帧与拖动均无需拉取参考帧或双倍预热），具备 **1 帧瞬时切镜检测（1-Frame SCD）**、**1D 周期性结构防碎裂**与**静态字幕/HUD 零漂移锁定**，同时完整保留 **NVIDIA Optical Flow**、**AMD FidelityFX** 与 Fusion **`MotionVectors`** 外部输入。
- **全 GPU 零拷贝管线、着色器提速与显存精简**：Resolve CUDA 显存直通 D3D12/D3D11 光流、DLSSNR 推理、GPU 抗闪烁与 **GPU Pass-Suffix 缓存**（v0.6.0 起开启抗闪烁时同样命中缓存，且暂停调节细节/Pass 2–3 参数保留缓存）；结合 15-pow 中性旁路、`MapLab` 12 次二分、`PrepareResidual` 与 `TemporalShader` `10×10` LDS 分块缓存、100% 比例单通直出合成、按需延迟分配与共享显存池，独立 GPU 探针在 RTX 5070 Ti 实测 **4K `3840×2160 @ 75%` 默认 `Laminar DIS++ Balanced` 仅 `8.62 ms/帧`（`116.0 FPS`）**（竖屏 `2160×2880 @ 75%` **`6.29 ms` / `159.0 FPS`**），暂停调参缓存命中仅 **`1.52 ms`（4K）/ `1.16 ms`（`2160×2880`）**，双实例 4K 本地显存占用降低 **`-993 MiB`**（`4,947.8 MiB`）。
- **Magpie 0.7.2 HDR Scheme B 与全色彩管线**：支持 `sRGB`、`Rec.709 (Gamma 2.4)`、`Rec.2020 PQ`、`Rec.2020 HLG`、`Linear Rec.709`、`Linear Rec.2020`。HDR 采用 **Log-sRGB 代理 + 参考白归一化线性 Oklab 残差 + Catmull-Rom 高光防振铃夹紧 + 100% 线性直加回填 + 白点归一化时域引导 `w/(1+|w|)`**，消除 HDR 高光色带与偏色并保留广色域信号。
- **一键推荐预设与完全向后兼容**：`Color & Tone` 分组新增 **`Apply Magpie 0.7.2 Preset`** 一键预设按钮（载入 `CC Small FP8` + `Laminar DIS++ Balanced` + `Flow` 抗闪烁及喜鹊保护曲线；保持各滑块默认中性值与所有选项末尾追加索引，**v0.3–v0.5 旧工程与 Fusion 合成零偏移无缝兼容**）；支持 Resolve Viewer 可拖拽分屏线（`Split View`）、8 种残差诊断视图、TDR 设备移除自动恢复，以及内置 `310.9.16.0` 社区兼容运行库的**双击一键安装/卸载**。

<details>
<summary>展开查看：RTX 5070 Ti 独立 GPU 管线探针基准（4K 3840×2160 & 2160×2880）</summary>

以下数据由独立 GPU 管线诊断探针（`ResolveDlss5PerformanceProbe.exe --gpu`，CUDA-D3D12 零拷贝）在 **RTX 5070 Ti** 上实测，反映插件纯 GPU 管线吞吐，**区别于 DaVinci Resolve 宿主 GUI 解码/页面调度下的实时回放与 Deliver 导出帧率**：

#### 4K `3840×2160`（`--gpu`，`75%` = `2880×1620`）

| 测试场景（`3840×2160`） | 耗时 (ms) | 吞吐 (FPS) | 说明 |
| :--- | :---: | :---: | --- |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75%（默认）** | **8.62 ms** | **116.0 FPS** | 前后向一致性校验 + 单通零拷贝（推荐默认） |
| **`Laminar DIS++ Quality` + DLSSNR @ 75%** | **10.24 ms** | **97.7 FPS** | `L1` 精细层精修（一键切换最高时域稳定性） |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%**（全分辨率） | **16.00 ms** | **62.5 FPS** | 4K 全分辨率推理 + `L1` 精修光流 |
| **`NVOF Balanced` + DLSSNR @ 75%** | **12.69 ms** | **78.8 FPS** | NVIDIA 硬件光流 `4×4 / MEDIUM` |
| **Frequency Split（No Flow）@ 75% / 100%** | **8.28 / 11.40 ms** | **120.8 / 87.7 FPS** | `10×10` LDS 分块 + 100% 单通直出合成 |
| **暂停同帧调参（Pass-Suffix Cache Hit @ 75%）** | **1.52 ms** | **657.9 FPS** | 开启 GPU 抗闪烁与调节后处理时同样命中 |

#### Portrait `2160×2880`（`--gpu`，`75%` = `1620×2160`）

| 测试场景（`2160×2880`） | 耗时 (ms) | 吞吐 (FPS) | 说明 |
| :--- | :---: | :---: | --- |
| **`Laminar DIS++ Balanced` + DLSSNR @ 75%（默认）** | **6.29 ms** | **159.0 FPS** | 较 v0.5.0 默认 `NVOF Balanced`（`10.27 ms`）快 **39%** |
| **`Laminar DIS++ Quality` + DLSSNR @ 100%**（全分辨率） | **10.13 ms** | **98.7 FPS** | 较 v0.5.0 `NVOF Balanced` 100%（`14.99 ms`）快 **32%** |
| **Frequency Split（No Flow）@ 75% / 100%** | **5.29 / 7.68 ms** | **189.0 / 130.2 FPS** | `10×10` LDS 分块 + 100% 单通直出合成 |
| **暂停同帧调参（Pass-Suffix Cache Hit @ 75%）** | **1.16 ms** | **862.1 FPS** | v0.5.0 为 `1.48 ms`；现支持开启抗闪烁时命中 |

- **多实例 4K 显存与硬件稳定性实测（`3840×2160`）**：双实例本地显存 **`4,947.8 MiB`**（较优化前 `5,941 MiB` 降低 **`-993 MiB`**）；9 实例 4K LRU 并发压测峰值池占用 **`1,917.8 / 6,144.0 MiB`**、总显存 **`6,225.1 MiB`**（活跃保活最近 2 个热实例、自动回收空闲片段显存并共享 `NeuralGpuPipeline` / `LaminarFlow`），UI 线程销毁 CUDA 桥接泄漏 **`0.0 MiB`**，D3D12 Debug Layer **`0` 报错**。

</details>

---

## 运行环境

- **系统与宿主**：Windows 10 / 11 x64；DaVinci Resolve 20 及以上（建议在 Resolve 偏好设置中启用 **CUDA** GPU 处理模式，以获得全 GPU 零拷贝加速）。
- **显卡与驱动**：支持 DLSSNR 的 NVIDIA RTX 显卡（推荐 RTX 40 / 50 系列）及最新 NVIDIA 驱动。
- **功能边界**：仅执行同分辨率神经画质增强，不包含超分辨率（Super Resolution）或插帧（Frame Generation）。

---

## 安装与卸载

从 [Releases](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/releases) 下载最新版 **`ResolveDLSS5-0.6.0-win64.zip`** 并**完整解压**，安装或卸载前请先**关闭 DaVinci Resolve**。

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

> Project Laminar v0.5.0 光流引擎已直接静态内置于 `ResolveDlss5.ofx`，除 `runtime\nvngx_dlssnr.dll` 外无需任何额外 DLL。请保持 `ResolveDlss5.ofx.bundle` 内部目录结构，不要将 `nvngx_dlssnr.dll` 复制到 DaVinci Resolve 安装目录或覆盖系统/游戏中的 NGX DLL。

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
    │   ├── Laminar-MPL-2.0.txt
    │   ├── NVIDIA-OpticalFlow-MIT.txt
    │   ├── NVIDIA-RTX-SDK.txt
    │   └── OFX-Support-Library-BSD-3-Clause.txt
    └── Win64\
        ├── ResolveDlss5.ofx            # OpenFX 插件主模块（已静态内置 Laminar v0.5.0 光流）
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
- **切换自定义 / RTX 50 原版 `nvngx_dlssnr.dll`**：默认随包附带与 Magpie Experimental 0.7.2 同源的 `310.9.16.0` 社区兼容版。如果你持有 RTX 50 NVIDIA 原版或其他兼容版本，可直接将该 DLL 文件**拖到 `Install.cmd` 图标上**自动校验并安装，或在手动安装后直接替换 `ResolveDlss5.ofx.bundle\Contents\Win64\runtime\nvngx_dlssnr.dll`。

</details>

---

## 快速上手

1. 启动 DaVinci Resolve，在 **Edit / Color / Fusion** 页面的效果库中展开 **OpenFX → DLSS Experimental**，将 **DLSS Neural Video Experimental** 拖放到片段或节点上。
2. 先在顶部快速栏确认 **Input Encoding** 与素材色彩空间一致；如需一键载入喜鹊调优参数，可点击 **Color & Tone** 分组顶部的 **`Apply Magpie 0.7.2 Preset`** 按钮。在 **Compare & Diagnostics** 中将 **Output View** 设为 **Split View**，即可直接在 Viewer 中拖拽分屏线对比调节。
3. **4K / 高分辨率预览提速建议**：
   - 在 **Neural Passes & Scale** 中将 **Inference Scale (%)** 调整为 **`50%–75%`**，画质损失极小而推理耗时显著降低；
   - 将 **Model Preset** 切换为 **`CC Small FP8 (Fast)`**（或点击 `Apply Magpie 0.7.2 Preset`）可进一步降低显存与推理耗时；
   - 在 **Motion & Anti-flicker** 中 **Laminar Flow Quality** 默认设为 **`Balanced`**（追求最高时域稳定性可一键切至 **`Quality`**，追求最低延迟可切至 **`Fast`**，固定机位镜头可将 **Flow Method** 设为 **`None`**）。

| 界面区域 | 包含的核心参数 |
| --- | --- |
| **顶部快速栏** | `Input Encoding`（6 种 SDR/HDR 空间）、`Model Preset`、`Overall Strength`、`Output Mix` |
| **Color & Tone** | `Apply Magpie 0.7.2 Preset`（一键推荐预设，含 `Balanced` 光流）、`Chroma Strength`、`Lightness`、`Midtone`、`Shadow / Darkening`、`Highlight / Brightening` |
| **Protection & Frequency** | `Chroma / Hue / Shadow / Highlight Protection`、`Overcorrection Limit`、`Low / High Frequency` |
| **Neural Passes & Scale** | `Pass Count`（1–3 层）、`Inference Scale (%)`（25–100%）、各层 `Style / Intensity / Local Tone / Structure / Skin / Auto Mask / UI Correction` |
| **HDR Reference** | 选择 PQ / HLG / Linear 时自动显示（HDR Scheme B）：`Reference White`、`Peak Luminance`、`Paper-White Scale`、`HDR Strength` |
| **Motion & Anti-flicker** | `Flow Method`（`None` / `AMD FidelityFX` / `NVIDIA Optical Flow` / **`Laminar DIS++` [默认]** / **`Laminar CPM-LK`**）、对应光流质量（`Fast / Balanced [默认] / Quality` 等）、Fusion 专属 `External MV`、5 种 `Anti-flicker` 模式与 `AF Flow Provider` |
| **Compare & Diagnostics** | `Output View`（含可拖拽 `Split View`）、`Residual Diagnostic`（8 种诊断视图）、`Premultiplied Alpha`、`Runtime Status`、`Enable NR`、`Reset History` |

<details>
<summary>展开查看：进阶文档与 Fusion 外部运动矢量</summary>

- **时域抗闪烁参数说明**：详见 [docs/ANTI_FLICKER.md](docs/ANTI_FLICKER.md)。
- **光流与 Fusion 外部 `MotionVectors` 输入说明**：详见 [docs/MOTION_VECTORS.md](docs/MOTION_VECTORS.md)。
- **运行库与第三方依赖说明**：详见 [docs/runtime-dependencies.md](docs/runtime-dependencies.md)。

</details>

---

## 常见问题与反馈

- **效果库里找不到 `DLSS Neural Video Experimental`？**
  - 确认已安装到 `C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle\Contents\Win64\ResolveDlss5.ofx`，解压时没有多嵌套一层 `0.6.0` 目录，并已完全重启 DaVinci Resolve。
- **预览很卡或怀疑未走全 GPU 零拷贝？**
  - 在 Resolve `Preferences → System → Memory and GPU` 中确认 GPU 处理模式为 **CUDA**（而非 OpenCL / CPU）。
  - 打开运行日志 `%LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log`，正常零拷贝渲染会记录 `CUDA-D3D12 zero-copy render ms: ... flow=laminar-dis`（或 `flow=nvof` / `flow=off`）。
- **遇到报错或效果异常？**
  - 前往 [Issues](https://github.com/SAOG0721/DaVinci-Resolve-DLSS5/issues) 提交反馈，并附上 `%LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log`、Resolve 版本、显卡型号、驱动版本与复现步骤。

---

## 源码构建与许可证

- **构建文档**：依赖配置（含 `LAMINAR_SDK_ROOT`）、CMake Presets、9 组 CTest 与性能探针命令见 [docs/BUILDING.md](docs/BUILDING.md)。
- **安装说明（压缩包同步版）**：见 [docs/RELEASE_INSTALL.md](docs/RELEASE_INSTALL.md)。
- **开源许可与二进制边界**：插件源码以 **GNU GPL v3（GPL-3.0-only）** 发布（见 [LICENSE](LICENSE)），内置的 Project Laminar v0.5.0（`MPL-2.0`）依 MPL-2.0 §3.3 合并在 GPL-3.0-only 下发布；Git 源码树与源码归档不含任何 DLL/SDK。第三方组件许可与随附社区运行库边界见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
