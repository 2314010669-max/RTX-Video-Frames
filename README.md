# RTX Video Frames

让 Windows 上正在播放的视频更流畅：选中浏览器或播放器窗口，实时生成中间帧并全屏预览。

## 第一次使用

1. 下载并双击 [Windows x64 安装程序](https://github.com/2314010669-max/RTX-Video-Frames/releases/download/v0.1.0/RTX-Video-Frames-Setup.exe)，点击「安装并打开」。安装仅用于当前用户。首次需要联网获取约 416 MiB 的 [NVIDIA Maxine 官方运行包](https://pypi.nvidia.com/nvidia-vfx/nvidia_vfx-0.2.0.0-cp312-abi3-win_amd64.whl)，安装程序会校验 SHA-256。
2. 播放视频，在程序里选中来源窗口，点「开始预览」。首次建议选 **1080p、120 FPS**。按 **F11** 进全屏，**Esc** 退出，**F8** 切换插帧和原帧。以后可以从 Windows 开始菜单打开 **RTX Video Frames**。

想用便携版时，在 [发布页](https://github.com/2314010669-max/RTX-Video-Frames/releases/tag/v0.1.0) 下载 **RTX-Video-Frames-Windows-x64.zip**，完整解压后双击 **Start-RTX-Video-Frames.cmd**。

预编译版提供 AI 插帧。AI 在显卡本地运行，无需 ChatGPT、API Key、订阅、Visual Studio、Python 或 CUDA Toolkit。首次下载依赖后，可以离线使用。RTX 超分和 HDR 请按下文自行构建增强版。

## 系统和显卡

| 项目 | 要求 |
| --- | --- |
| 系统 | 目标为 Windows 11 x64 24H2 或更新版本。此发布版在 Windows 11 25H2 上验证。 |
| 显卡 | 当前程序识别 GeForce RTX 50 系及 RTX 4060 Laptop GPU。已实测桌面 RTX 5060 Ti，RTX 5060 Laptop 和 RTX 4060 Laptop 仍待实机反馈。没有受支持的 NVIDIA 独显时无法运行此版本。 |
| 驱动 | 请使用 [NVIDIA 驱动下载](https://www.nvidia.com/Download/index.aspx)中适用于你显卡的近期驱动。 |
| 帧率 | 120、240 FPS 是目标上限。实际帧率受片源、屏幕刷新率、显卡功耗和分辨率影响。 |

笔记本使用混合显卡时，请确认独显可用。来源窗口被最小化、受内容保护或没有持续播放时，可能无法捕获视频。

## 下载与安全

- 认准本仓库发布页。安装程序对应 `RTX-Video-Frames-Setup.sha256.txt`，便携包对应 `SHA256SUMS.txt`。可用 PowerShell 的 `Get-FileHash -Algorithm SHA256` 核对。
- EXE 暂无代码签名，Windows SmartScreen 可能提示未知发布者。校验值可用于核对文件完整性。若安全软件拦截，保留提示和检测名称到 [Issues](https://github.com/2314010669-max/RTX-Video-Frames/issues)反馈。
- ZIP 内是应用和启动脚本，Maxine 由用户从 NVIDIA 官方地址单独获取。有关依赖条款和出处，请见 [第三方依赖](THIRD_PARTY.md)。

## NVIDIA 官方下载

| 资源 | 什么时候需要 |
| --- | --- |
| [Maxine VFX Windows x64 运行包](https://pypi.nvidia.com/nvidia-vfx/nvidia_vfx-0.2.0.0-cp312-abi3-win_amd64.whl) | 首次安装时自动下载。便携版由启动脚本获取同一文件。运行程序无需 Python。 |
| [GeForce 显卡驱动](https://www.nvidia.com/en-us/drivers/) | 需要安装或更新驱动时，按自己的显卡型号选用。 |
| [Maxine VFX SDK 官方 GitHub](https://github.com/NVIDIA-Maxine/Maxine-VFX-SDK) · [Windows SDK 安装文档](https://docs.nvidia.com/maxine/vfx/latest/WindowsVFXSDK/InstalltheVFXSDK.html) | 从源码构建时获取头文件，或按 NVIDIA 的说明自行安装 SDK。 |
| [RTX Video SDK 官方下载页](https://developer.nvidia.com/rtx-video-sdk/getting-started) | 构建 RTX 超分和 HDR 增强版时需要。当前项目按 SDK 1.1.0 构建。 |

## 从源码构建

仅在需要修改代码，或需要 RTX 超分及 HDR 时执行本节。需要 Visual Studio 2022 的 C++ x64 工具和 Windows SDK。路径示例中的目录请替换为你自己的 SDK 解压位置。

1. 从 [NVIDIA Maxine VFX SDK](https://github.com/NVIDIA-Maxine/Maxine-VFX-SDK) 获取 C++ 头文件。构建脚本使用 SDK 根目录下的 `nvvfx/include` 和 `samples/external/cuda/include`。
2. 在仓库根目录打开 **x64 Native Tools Command Prompt for VS 2022**，按需求运行其中一条命令：

   ```bat
   rem 只构建插帧
   Build-Native.cmd "<Maxine SDK 目录>"

   rem 构建插帧、RTX 超分和 HDR
   Build-Native.cmd "<Maxine SDK 目录>" "<RTX Video SDK 1.1.0 目录>"
   ```

3. 输出是 `.build/RTX-Video-Frames.exe`。将启动脚本与 EXE 放在同一目录即可自助获取 Maxine 运行库。增强版还需将自行取得的 `nvngx_vsr.dll` 和 `nvngx_truehdr.dll` 放入 EXE 旁的 `rtx-video-runtime`，也可以用 `--features` 指定目录。RTX HDR 需要在 Windows 中开启 HDR。

编译仅插帧版后，可运行 `Build-Setup.cmd` 生成 `.build/RTX-Video-Frames-Setup.exe`。脚本使用 Windows 自带的 .NET Framework 编译器。

## 反馈兼容性问题

在 [Issues](https://github.com/2314010669-max/RTX-Video-Frames/issues) 中附上系统版本、GPU 和驱动版本、预览模式、来源应用，以及完整错误提示。有条件的话注明是否在笔记本混合显卡模式下运行。

## 学习用途与依赖许可

本仓库公开项目源码，供开源学习与技术交流。项目源码目前暂未选定开源许可证。

NVIDIA 的 SDK、运行库和模型由 NVIDIA 提供，适用各自的许可条款，由用户从官方渠道获取。第三方来源与条款见 [THIRD_PARTY.md](THIRD_PARTY.md)。
