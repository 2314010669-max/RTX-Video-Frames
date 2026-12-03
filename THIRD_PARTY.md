# 第三方依赖与来源

| 组件 | 官方来源 | 用途 |
|---|---|---|
| NVIDIA Maxine VFX SDK API 和示例 | [NVIDIA 官方 GitHub](https://github.com/NVIDIA-Maxine/Maxine-VFX-SDK) · [上游许可证](https://github.com/NVIDIA-Maxine/Maxine-VFX-SDK/blob/main/LICENSE) | 提供 API 头文件和供开发参考的示例。 |
| NVIDIA Maxine VFX 运行库及模型 | [官方 Windows 安装文档](https://docs.nvidia.com/maxine/vfx/latest/WindowsVFXSDK/InstalltheVFXSDK.html) · [NVIDIA NGC](https://catalog.ngc.nvidia.com/orgs/nvidia/maxine/collections/maxine_vfx_sdk/-) | 提供 Video Frame Generation。获取适配的 1.3.0 运行库和插帧功能组件。 |
| NVIDIA RTX Video SDK | [NVIDIA 官方下载入口](https://developer.nvidia.com/rtx-video-sdk) | RTX Video 超分和 HDR 所需头文件、链接库与运行组件。此工程按 SDK 1.1.0 构建。 |
| NVIDIA CUDA | [NVIDIA CUDA Toolkit](https://developer.nvidia.com/cuda-downloads) | GPU 互操作使用 CUDA 头文件和 CUDA 12 运行库。 |
| Windows SDK | [Microsoft Windows SDK](https://developer.microsoft.com/windows/downloads/windows-sdk/) | 提供 Windows Graphics Capture、Direct3D 11、DXGI 和 Win32 API。 |

仓库分发应用源码和构建脚本。NVIDIA 的 SDK 文件、DLL、静态库、模型、安装程序与运行包由开发者从官方入口获取。GitHub 上游公开的 API 和示例适用其各自的许可证。二进制、模型和 SDK 安装包适用 NVIDIA 对相应下载版本提供的条款。分发含 NVIDIA 组件的构建产物前，应核对所用版本的分发条款。引用上游链接不会授予额外许可。

本机测试所用的 Maxine 1.3.0 DLL 也可从 NVIDIA 发布的 [Windows x64 Python VFX 0.2.0.0 wheel](https://pypi.nvidia.com/nvidia-vfx/nvidia_vfx-0.2.0.0-cp312-abi3-win_amd64.whl) 获取，组件位于包内的 `nvvfx/libs`。该 wheel 只需在本地解包，C++ 程序运行无需安装 Python。测试所用文件的 SHA-256 为 `cebaa12411f7e22b39293205c5c4d07b8073d14ca1e0e7727ee4375207a36445`。

M2M-VFI 和 NVAPI／Reflex 仅用于独立实验，本版本源码未引入这些实验代码或资源。
