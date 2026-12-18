# 开发版构建与迁移 · R143 兼容环境

本页只用于保留外部 FC1307 8051 运行环境及旧版曲库。R144 便携版请直接阅读[下载、编译与首次启动](README.md)和[使用指南](standalone/GUIDE.txt)，无需按本页配置绝对路径。

在仓库的 `classic7-desktop` 目录中执行下述命令。本机已安装版本可以从 [入口与操作](README.md) 直接启动。

## 保留已有曲库

1. 先在 Windows 安全弹出虚拟 iPod，再断开线缆并退出模拟器。等存储进程结束，备份整个 `userdata`，包含同目录的 WAL、SHM、虚拟盘描述和设备身份。保留 `backup` 与只读底盘。
2. 确认底盘内容和绝对路径一致。SQLite 覆盖盘检查原路径、长度、首尾扇区摘要与容量。换电脑时给相同底盘安排相同路径，只改 JSON 中的盘符不能迁移既有覆盖盘。匹配失败时保留原件并检查路径，切勿重新建盘。
3. 把桌面版放在单独目录，复制 `paths.example.json` 为 `paths.local.json`，按下表填写绝对路径。创建本地副本时保留原始 `userdata` 目录层级，不要同时运行两个实例操作同一块盘。仅在新建隔离测试盘时运行 `tools/create_windows_disk.py`。
4. 在新目录先核对源码，再编译到空白临时目录。把生成的 `bin` 和 `engine` 放在源码目录旁，与 `src`、`host`、`storage` 同级。首次启动使用副本，确认曲库、按键、声音和退出正常后再切换到日常使用的目录。

## 依赖和路径

| 配置键 | 要求 |
| --- | --- |
| `runtime` | 配套 FC1307 playback-runtime，含 `bridge/large-capacity/src/qemu_fc1307_backend.py` 及其依赖 |
| `seed` | 与覆盖盘匹配的只读基础镜像 |
| `payload` | 兼容的启动固件。本次验证使用 revB 2.0.4 |
| `mingw` | MSYS2 的 MinGW64 前缀，运行还需要其 `bin` 中的动态库 |
| `qemu_source` | 包含 `include`、`pc-bios` 的 [基础源码](https://github.com/gamehhh7/qemu-ipod-classic/tree/1c33be87c7e97b56053142ae9d7f0686feaed504) |
| `qemu_build` | 与上述源码和 ABI 匹配的 Windows x64 ARM softmmu 构建树。应已有生成头文件、`qemu.syms` 和 [链接清单](build/link.rsp) 所需对象及库 |

每个键均可用 `CLASSIC7_` 加大写键名覆盖。Python 路径用 `CLASSIC7_PYTHON` 指定，默认查找本用户 Python 3.11。桌面运行依赖 .NET Framework 4.x 和 WinForms，编译还需要配套的 64 位 C# 编译器。Windows USB 挂载需要已安装的 USB/IP UDE 驱动和 `%ProgramFiles%\USBip\usbip.exe`。离线测试无需连接 USB。

## 编译和验证

仓库提供桌面增量源码。构建工具在已有的 ARM 构建树旁编译 25 个目标并重新链接。基础工程的配置、生成文件和 FC1307 运行库仍是外部依赖。换工具链或更换基础工程时，先核对 [目标清单及头文件顺序](build/qemu.py)。通用 USB 桥和桌面控制器各有一套私有头文件，不能按同名直接合并。

在 PowerShell 中执行。将示例目录改为本次单独的输出位置。构建目录必须是新路径，不能位于当前源码或基础 QEMU 工程内。

```powershell
$work = 'D:\Classic7Build\development'
New-Item -ItemType Directory -Path "$work\tmp" -Force
python -B verify_delivery.py --source
python -B run_tests.py --host-only --temp "$work\tmp"
python -B run_tests.py --temp "$work\tmp"
python -B build_engine.py --stage "$work\release" --ffmpeg-prefix 'D:\Classic7\codecs' --jobs 4
```

- 公开源码构建需提供兼容 FFmpeg 9.1 的 `include`、`lib`、`bin`。版本、配置与源码校验见 [ffmpeg-configure.txt](build/ffmpeg-configure.txt)，动态库名见 [codecs.json](build/codecs.json)，许可见 [LGPL 2.1](build/FFmpeg-LGPL-2.1.txt)。本机完整安装可省略 `--ffmpeg-prefix`，构建器会先校验本地 SDK 和三份动态库。
- `--host-only` 跳过需 FC1307 的存储检查。编译时对应选项为 `--skip-runtime-tests`。编译器还会运行 C 和 C# 测试，并写出 `native-inputs.txt`。若有未编入的原生文件，构建失败。
- `SOURCE-SHA256SUMS` 覆盖公开文件。配套本机安装的 `SHA256SUMS` 还覆盖五个运行文件、SDK 和前一份清单。独立编译的 C# 程序集标识可能不同。源码、配置或运行文件变更后，请先查清差异再更新清单。
- `python -B tests/bench_storage.py --reads 256 --sectors 128 --temp "$work\tmp"` 使用临时底盘和 TCP 后端，测量 64 KiB 连续读。它不连接 Windows 磁盘。

## 代码位置

| 目录 | 内容 |
| --- | --- |
| `src/desktop` | 启动参数、窗口、输入、QMP、RFB、进程生命周期、截图和日志保留 |
| `src/native` | 板级设备、声音、视频、显示、DMA、时钟和通用 USB 桥 |
| `src/usb`、`src/include`、`src/audio` | USB 设备、桌面控制器、私有协议、休眠及计时器 |
| `host`、`host/frontend` | 线缆、复位与枚举、端点请求、Windows 会话和 USB/IP |
| `storage` | FC1307 后端、SQLite 事务、后台检查点和配置路径 |
| `build`、`tests`、`tools` | 增量构建配置、离线回归、虚拟盘和测量工具 |

R142 的 `Classic7.cs` 和散落在验收快照中的工程文件已经移入各模块。上一版完整源码可见 [R142 提交](https://github.com/gamehhh7/qemu-ipod-classic/tree/577cfd9ed84c066972c0ca028dd9ee26f2c53e47/classic7-desktop)。若本机存在 `history/Classic7-pre-R143.zip`，其中的 `index.json` 按原路径记录去重后的条目、长度和 SHA-256。该包仅供查阅旧调试资料，可能包含内存片段和私有路径。

## 诊断与复测

- `--render-regression` 用合成画面检查四种窗口尺寸。`--self-test` 启动固件并测试输入，不自动挂载 Windows。连接按钮或显式 USB 测试参数仍可能真的挂载虚拟设备。先备份，自动化测量使用一次性副本。
- 日常保留默认时钟。`CLASSIC7_DIAGNOSTICS=1` 开启详细日志，`CLASSIC7_USB_TIMING=1` 开启 USB 计时。休眠观察可单独设置 `CLASSIC7_WAKE_TRACE=1`。保存内存还需指定 `CLASSIC7_WAKE_DUMP_DIR` 为已存在的绝对目录。不要上传原始日志、截图或内存。
- 正常关闭后查看 `runs` 中该次的 `events.jsonl`，确认 `owned_processes_stopped`。出现 `forced_exit` 或存储异常时保留该次日志和完整磁盘副本，再排查。

### Windows 虚拟盘实测工具

在有独立设备身份的空白测试安装中操作。先用 USB 按钮连接，等 Windows 完成卷挂载。测试脚本会在该虚拟盘上创建一个随机命名的新文件并保留它。每次输出都选择不存在的本地 JSON 文件。不要把报告写到测试卷上。

1. `python -B tools/virtual_pnp_inventory.py "$work\device.json"` 记录当前虚拟 USB、磁盘和父设备链。该工具按测试机的 USB/IP UDE 设备布局识别。检测不到唯一匹配项时停止。
2. `.\tools\measure_virtual_transfer.ps1 -Witness "$work\device.json" -OutputPath "$work\write.json" -ByteCount 33554432` 重新核对设备、4096 字节扇区、8 GiB FAT32 分区和卷路径。Windows 刚识别设备时磁盘几何信息可能尚未就绪，此时等待卷出现后再测。
3. 在 Windows 安全弹出，或运行 `python -B tools/eject_virtual_disk.py "$work\device.json" "$work\eject.json"` 并检查返回值为零。弹出成功后再断开模拟线缆并退出。
4. `python -B tools/inspect_virtual_volume.py --output "$work\fat.json" --verify-transfer "$work\write.json"` 从覆盖盘独立核对文件。可以重复提供 `--verify-transfer` 来检查多个文件。报告含文件名，请留在本地。
5. 若要测量独立读取，重新挂载后获取新的设备记录，再运行测量脚本，改传 `-ReadManifest "$work\write.json"` 和全新的 `-OutputPath`。结束后按第 3 步弹出。
