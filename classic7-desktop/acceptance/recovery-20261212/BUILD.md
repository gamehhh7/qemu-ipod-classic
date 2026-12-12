# R142 构建说明

这是一套 Windows 增量构建。在已有项目上，`build_engine.py` 会从源码编译桌面程序、板级设备和音频后端，继续使用原 QEMU 构建树中的通用目标文件、生成头文件与静态库。它不会打开用户介质、启动固件、连接 USB 或覆盖安装目录。

## 依赖

- 使用 `1c33be87c7e97b56053142ae9d7f0686feaed504` 对应的 QEMU 源码和项目匹配的 MinGW64 ARM softmmu 构建树。原构建树的路径、排序和链接选项分别记录在 [compile.json](compile.json) 与 [link.rsp](link.rsp)。其中的 QEMU 源码目录、构建目录和 MSYS2 前缀要与本机一致。
- 使用 Python 3.11 或更高版本、64 位 .NET Framework 自带的 C# 编译器和 MSYS2 MinGW64。启动器默认在当前用户本地应用数据目录下查找 Python 3.11，也可以用 `CLASSIC7_PYTHON` 指向已有解释器。
- 数值解码使用未修改的 [FFmpeg 9.1](https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz)。[构建选项](ffmpeg-configure.txt) 中列出了发行包摘要、签名指纹及 MinGW64 命令。该配置仅启用H.264、AAC、ALAC 解码器、工具库和采样率转换，采用动态链接。许可见 [LGPL 2.1](FFmpeg-LGPL-2.1.txt)。
- 编译以外，实际运行还要配置 `Classic7.cs` 中的运行时、固件、只读种子和工具链路径，已有的 `storage`、`host` 和私有设备配置也要就位。源码仓库不分发这些私有数据。

## 重新编译

在桌面项目根目录选一个位于 `K:\CodexResources` 下、尚不存在且不含空格的目录。本机已安装副本带有经过校验的三个动态库，以及只含头文件和导入库的 `codec-sdk.zip`。

```powershell
python .\build_engine.py --stage K:\CodexResources\2026-12-13\r142-check
```

从 GitHub 获取源码时，先按 `ffmpeg-configure.txt` 编译库。下面的前缀目录应直接含有 `bin`、`include` 和 `lib`。显式指定前缀时会使用指定目录中的库，并在构建后打印实际哈希。

```powershell
python .\build_engine.py --stage K:\CodexResources\2026-12-13\r142-check-source --ffmpeg-prefix K:\CodexResources\2026-12-13\r142-tools\deps\codecs
```

所有桌面专用目标文件都会重新编译，构建不再读早期的 `engine/objects` 目录。脚本使用桌面根目录的 `Classic7.cs` 和 `src`、本目录下的 `src` 与 `validation`。前者保留主机、定时器及 USB 代码，后者包含 R142 音视频、电源和时钟实现。为重建旧静态目标，`src/base` 还提供了所需的 USB、时钟源文件与不同版本的兼容头文件。

输出目录下的 `bin` 和 `engine` 是构建产物。构建脚本会测试 AVC、AAC、ALAC、画面合成、音频队列、时钟、SM1、DMA、输入和截图轮换。程序集标识会随旧版 C# 编译器的每次构建变化。原生核心与解码库可对照 [测量记录](EVIDENCE.json)。本机已安装版本可另用 `python verify_delivery.py` 检查文件。仍需现有 QEMU 构建树，尚未验证在全新 Windows 环境上从零搭建。
