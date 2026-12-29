Resolve DLSS5 Neural Filter 0.6.0 — 安装与卸载说明
================================================

开始前请先完全关闭 DaVinci Resolve（Resolve.exe）。

------------------------------------------------
方式一：脚本一键安装 / 卸载（推荐）
------------------------------------------------
1. 完整解压当前压缩包（不要直接在压缩软件里双击运行）。
2. 双击运行 Install.cmd：
   - 会自动校验插件与运行库完整性、检测 DaVinci Resolve 是否已关闭；
   - 写入 C:\Program Files\Common Files\OFX\Plugins 时会自动弹窗请求管理员权限（UAC）；
   - 覆盖旧版本前会自动备份旧插件并生成收据至：
     %LOCALAPPDATA%\ResolveDlss5\Backups
3. 如需卸载：关闭 DaVinci Resolve 后双击运行 Uninstall.cmd，只会移除本插件目录，不影响 Resolve 或其他 OFX 插件。

------------------------------------------------
方式二：手动复制安装
------------------------------------------------
1. 完整解压当前压缩包并关闭 DaVinci Resolve。
2. 将压缩包中的 ResolveDlss5.ofx.bundle 整个文件夹复制到：
   C:\Program Files\Common Files\OFX\Plugins\
3. 启动 DaVinci Resolve，在效果库「OpenFX → DLSS Experimental」中添加「DLSS Neural Video Experimental」。
4. 手动卸载时，关闭 Resolve 并直接删除 C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle 即可。

安装后的关键目录结构：
  C:\Program Files\Common Files\OFX\Plugins\ResolveDlss5.ofx.bundle\
    Contents\
      LICENSE
      THIRD_PARTY_NOTICES.md
      package.json
      licenses\                    （含 OFX、NVIDIA、AMD 与 Laminar MPL-2.0 许可文本）
      Win64\
        ResolveDlss5.ofx           （已直接内置 Project Laminar v0.5.0 光流引擎）
        runtime\nvngx_dlssnr.dll   （内置 310.9.16.0 社区兼容运行库）

------------------------------------------------
注意事项与进阶操作
------------------------------------------------
- 内置光流无需额外 DLL：
  Project Laminar v0.5.0（Laminar DIS++ / Laminar CPM-LK）及其 19 个计算着色器已直接静态编译进
  ResolveDlss5.ofx 本体，除 runtime\nvngx_dlssnr.dll 外无需安装或附带任何其他 DLL。
- 请保持 ResolveDlss5.ofx.bundle 内部结构完整，不要把 nvngx_dlssnr.dll 移入 Resolve 安装目录。
- 切换自定义 / RTX 50 原版运行库：
  可将其他兼容版本的 nvngx_dlssnr.dll 直接拖到 Install.cmd 图标上自动校验安装，
  或在手动安装后替换 ResolveDlss5.ofx.bundle\Contents\Win64\runtime\nvngx_dlssnr.dll。
- 回退到上一版本：
  关闭 Resolve，在管理员 PowerShell 中运行：
  .\installer\Restore.ps1 -Receipt "<备份目录中的 receipt.json 路径>" -Apply
- 性能建议：
  请在 Resolve 偏好设置中启用 CUDA GPU 处理模式以获得全 GPU 零拷贝加速；
  运行日志位于 %LOCALAPPDATA%\ResolveDlss5\ResolveDlss5.log。

================================================
English Summary (v0.6.0)
================================================
Close DaVinci Resolve completely before installing or uninstalling.
- One-Click (Recommended): Extract the entire archive and double-click Install.cmd
  (verifies plugin/runtime integrity, checks if Resolve is running, auto-elevates via UAC,
  and backs up any existing bundle under %LOCALAPPDATA%\ResolveDlss5\Backups).
  Double-click Uninstall.cmd to cleanly remove ResolveDlss5.ofx.bundle.
- Manual Install: Copy the entire extracted "ResolveDlss5.ofx.bundle" folder into:
  C:\Program Files\Common Files\OFX\Plugins\
- Built-in Laminar v0.5.0 Optical Flow: Project Laminar v0.5.0 (DIS++ / CPM-LK and all 19 SM 5.0
  compute shaders) is compiled directly into ResolveDlss5.ofx — no extra DLL is needed beyond
  runtime\nvngx_dlssnr.dll.
- Custom / RTX 50 NVIDIA original runtime: Drag a compatible nvngx_dlssnr.dll onto Install.cmd,
  or replace ResolveDlss5.ofx.bundle\Contents\Win64\runtime\nvngx_dlssnr.dll after copying.
- Rollback: Close Resolve and run in Administrator PowerShell:
  .\installer\Restore.ps1 -Receipt "<path-to-receipt.json>" -Apply
- Launch Resolve and add OpenFX -> DLSS Experimental -> DLSS Neural Video Experimental.
  More details: https://github.com/SAOG0721/DaVinci-Resolve-DLSS5
