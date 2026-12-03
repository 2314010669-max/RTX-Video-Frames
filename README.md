# RTX 视频插帧 · C++

Windows x64 实时视频插帧工具。使用 Windows Graphics Capture 捕获窗口、NVIDIA Maxine 生成中间帧，并通过 Direct3D 11 和 DXGI 呈现。可选 NVIDIA RTX Video 超分辨率与 HDR。

## 从源码构建

需要 Visual Studio 2022 的 C++ x64 工具、Windows SDK 以及自行从 NVIDIA 获取的依赖。下载入口和许可说明见 [第三方依赖](THIRD_PARTY.md)。

1. 准备 NVIDIA Maxine 的 C++ 头文件目录。构建脚本使用 Maxine SDK 根目录下的 `nvvfx/include` 和 `samples/external/cuda/include`。
2. 解压 NVIDIA RTX Video SDK 1.1.0。构建脚本使用其 `include` 和 `lib/Windows/x64/nvsdk_ngx_s.lib`。
3. 在仓库根目录打开 **x64 Native Tools Command Prompt for VS 2022**，运行：

   ```bat
   Build-Native.cmd "D:\SDKs\Maxine-VFX-SDK" "D:\SDKs\RTX-Video-SDK"
   ```

4. 输出为 `.build/RTX-Video-Native.exe`。按 NVIDIA 的条款在本机准备以下运行组件。可以将目录放在可执行文件旁边，或分别通过 `--runtime`、`--features` 指向本机目录。

   | 目录 | 组件 |
   |---|---|
   | `nvidia-runtime` | `NVVideoEffects.dll`、`NVCVImage.dll`、`nvVFXVideoFrameGeneration.dll`、`cudart64_12.dll` 和 NVIDIA 文档列出的其他依赖。程序要求 Maxine 运行库报告版本 1.3.0。 |
   | `rtx-video-runtime` | RTX Video SDK 对应的 `nvngx_vsr.dll` 和 `nvngx_truehdr.dll`。仅使用插帧时可以关闭超分和 HDR。 |

## 使用

打开一个正在播放视频的窗口，在程序里选择来源并点击「开始预览」。按 `F11` 切换全屏，`Esc` 退出全屏，`F8` 切换插帧和原帧对照。全屏左上角显示原始帧率和插帧后的预览帧率。帧率选项是目标上限，实际速度随来源、分辨率、超分档位以及 GPU 和显示器而变。RTX HDR 需要系统 HDR。

本项目在桌面 RTX 5060 Ti 上进行了测试。程序可识别 GeForce RTX 50 系和 RTX 4060 Laptop GPU。RTX 5060 Laptop 和 RTX 4060 Laptop 的实机结果仍待验证。

## 许可

项目源码暂未指定开源许可证。第三方资源适用其各自的许可，详见 [第三方依赖](THIRD_PARTY.md)。
