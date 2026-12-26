# iPod Classic 7 桌面版 · R147

Windows 10/11 x64 · S5L8702 · iPod Classic 35.2.0.4（revB）

R147 按实体 iPod 校准了[闹钟和蜂鸣器](#闹钟和蜂鸣器)，改善闹铃音色、滚轮轻响和按键反馈。原厂系统继续控制音高和节奏，可使用自己的单音铃声。使用闹钟时请保持电脑唤醒、模拟器运行。

| 我想做什么 | 从哪里开始 |
| --- | --- |
| 直接运行 | 下载 [Classic7-R147-Windows-x64.zip](https://github.com/gamehhh7/qemu-ipod-classic/releases/download/classic7-r147/Classic7-R147-Windows-x64.zip)，完整解压，放入自己的固件，双击 `iPodClassic7.exe` |
| 从源码编译 | 下载 [R147 完整源码 ZIP](https://github.com/gamehhh7/qemu-ipod-classic/archive/refs/tags/classic7-r147.zip)，完整解压，双击仓库根目录的 `Build-Classic7.cmd` |
| 查看详细步骤 | [中文使用指南](standalone/GUIDE.txt) · [更新记录](CHANGELOG.md) · [R147 验证](docs/DEVICE-NOTES.md#r147-蜂鸣器真机校准) · [R145 性能测试](docs/R145-review.md) · [R147 发布页](https://github.com/gamehhh7/qemu-ipod-classic/releases/tag/classic7-r147) |

## 准备固件

只需下列任意一组。公开包不含 Apple 固件、控制器固件、个人设备身份或曲库。

1. **有个人固件包**。将 `Classic7-2.0.4.c7fw` 放进 `firmware` 文件夹，或拖入首次启动窗口。可离线使用。不要解压它。
2. **有旧开发版**。启动便携版，选择旧版的 `paths.local.json`。确认原配置中的 `seed` 和 `payload` 仍然存在。向导只读取系统分区和 OSOS，不复制旧盘数据。导入成功后可双击 `导出个人固件.cmd` 生成自己的 .c7fw。
3. **分开准备**。把自己备份的已解密 OSOS 放入 `firmware`，再点击「下载 Apple IPSW」，或从 [Apple 原始下载地址](https://secure-appldnld.apple.com/iPod/SBML/osx/bundles/061-7299.20091217.Bghyt/iPod_35.2.0.4.ipsw) 保存为 `iPod_35.2.0.4.ipsw` 并放到同一目录。保留 .ipsw 后缀，无需解压。也支持从这份 IPSW 取出的 `Firmware-35.9.0.4`。

**只有 IPSW 无法启动。** Apple 包中的 OSOS 仍然加密。需要已解密的启动文件，或者已包含它的私人 .c7fw。项目不分发该文件或解密密钥。请只使用有权使用的固件。

| 文件 | 字节数 | SHA-256 |
| --- | ---: | --- |
| iPod_35.2.0.4.ipsw | 61,118,350 | `7ef835c74b08f0bda3566001496cb764afbe0600cb1afec1145c259bc34ad7d0` |
| osos.payload.bin | 10,597,872 | `178923a733182575dbdc9b874ff041ef218fc72a5cde76a4640783f5fff15b25` |

可用 `Get-FileHash -Algorithm SHA256 .\firmware\osos.payload.bin` 检查裸文件。也支持带 2,048 字节头的 `osos.fw.decrypted` 或 `osos.fw.recovered.decrypted`，导入时校验去头后的内容。

## 建盘、启动和备份

- 解压到可写目录。第一次启动自动建立 **8 GiB FAT32** 虚拟盘，也可以先双击 `创建虚拟磁盘.cmd`。只操作安装目录中的文件，无需选择物理磁盘或运行格式化命令。
- 初始数据库约 52 KiB，系统镜像和启动文件另占约 100 MiB。随写入增加空间占用。空盘没有音乐，看到语言选择页后用滚轮选择，按中心键或 Enter 确认。
- **选完语言后请在主菜单点「保存设置」或按 Ctrl+S**，等窗口底部确认偏好文件。固件会短暂切换到模拟底座模式，无需 Windows USB 驱动。请先暂停播放、解锁 Hold 并断开 USB。新盘直接关窗时可能尚未保存语言。
- 已有磁盘只做校验，发现不完整配置会停止。要另一块空盘，请解压到新目录。不要删旧盘来排查问题。
- 安全弹出 USB 并退出程序后，备份整个 `userdata`（包括 SQLite 旁文件、`system` 和虚拟身份）。移动时复制整个便携版目录即可。升级时把旧便携版的整个 `userdata` 放进空白新目录再启动。
- 以前的开发版使用绝对路径绑定，保留原安装和原盘，参考[开发版迁移说明](MIGRATION-HANDOFF.md)。固件导入与导出都不包含音乐和个人数据。

## 闹钟和蜂鸣器

1. 在「设置 → 日期与时间」核对日期、时区和时间。旧盘里可能留有以前手动设置的偏移。
2. 进入「附加功能 → 闹铃提醒 → 建立闹铃提醒」。打开闹铃，选好日期、时间和重复周期。临近午夜时请核对日期，新闹钟默认时间可能已经是第二天。
3. 在「声音 → 铃声」里选择「嘟嘟声」或自定义曲名，按中心键确认。用 MENU 返回闹铃列表核对。要在重开后保留设置，可回到主菜单按 Ctrl+S，等模拟底座断开、重新出现主菜单再退出。
4. 保持电脑唤醒、模拟器运行，Windows 当前播放设备和模拟器音量可听。响铃时转动滚轮选择「退出」或「小睡」，按中心键确认。Hold 锁定时先解锁。关闭程序后没有后台闹钟。

**自定义铃声**　在 Windows 挂载的虚拟 iPod 上，打开隐藏文件夹 `iPod_Control\Tones`。把单音旋律保存为 `Chime.tone`，放入这个目录。保留默认文件。安全弹出虚拟盘、断开 USB 后再查看铃声列表。若仍显示旧列表，正常关闭模拟器并重开。

```text
Chime
523 160
0 40
659 200
784 360
```

第一行是显示名，其余每行是频率（Hz）与时长（毫秒）。两个整数用空格分开，0 Hz 表示休止。建议英文短名称、ASCII 和 LF 换行，注意扩展名不要变成 `.tone.txt`。MIDI 需要先提取单音轨，把音高转换为频率、拍数按速度表换算到毫秒。普通音乐文件可以通过固件的「播放列表」选项使用。

「设置 → 按键音」控制滚轮和按键反馈，关闭它仍可使用闹钟。固件 2.0.4 的用户闹钟有一分钟附加延时。默认按菜单时间响铃，需要保留固件的原始计时行为时可设置环境变量 `CLASSIC7_RAW_RTC=1` 再启动。

## 源码一键编译

从旧版升级时，请把完整源码解压到新目录。已有本地改动请先备份。

要求 Windows 10/11 x64 和 .NET Framework 4.8。第一次编译需要网络及约 2 GiB 可用空间。建议解压到简短的英文路径，例如 `D:\C7`。请保留整棵仓库，单独复制 `classic7-desktop` 子目录会缺少 QEMU 源文件。

1. 双击根目录的 `Build-Classic7.cmd`，或双击本目录的 `Build.cmd`。
2. 脚本按 [dependencies.json](standalone/dependencies.json) 下载并校验 Windows 嵌入式 Python、MinGW64 和 [构建输入包](https://github.com/gamehhh7/qemu-ipod-classic/releases/download/classic7-r144/Classic7-win64-build-inputs-r144.zip)。编译工具缓存在 `%LOCALAPPDATA%\Classic7\build`，无需管理员权限或全局安装。构建输入包包含生成的 C 源码、表、配置头和 FFmpeg 开发文件及动态库。
3. 从源码编译 1,523 个 QEMU 基础单元、25 个桌面模块和 WinForms 启动器，运行音视频、USB、输入、窗口以及无固件启动检测。
4. 当前源码的输出在 `classic7-desktop\dist\Classic7-R147-Windows-x64.zip`。第一次还会生成同名解压目录。再次编译只更新 ZIP，保留已有解压目录。使用最新 ZIP 时请另选空目录。

从本目录运行可选的命令行构建。使用离线模式前，需在同一缓存中成功准备过所有依赖。

```powershell
$env:CLASSIC7_NO_PAUSE = '1'
$env:CLASSIC7_BUILD_CACHE = 'D:\Classic7Cache'
.\Build.cmd --dependencies-only
$env:CLASSIC7_OFFLINE = '1'
.\Build.cmd --jobs 4
```

构建输入和产物说明见 [standalone](standalone/README.md)。使用系统 Python 校验公开源码时，可在本目录运行 `python -B verify_delivery.py --source`。GitHub 自动生成的 Source code ZIP 需要编译。下载页中名称含 build-inputs 的包供构建脚本使用。

## 操作和传歌

| 操作 | 鼠标或键盘 |
| --- | --- |
| 滚动 | 沿滚轮拖动或使用鼠标滚轮 |
| 选择 | 中键区域或 Enter |
| 返回 | MENU、M 或上方向键 |
| 播放和暂停 | 播放键、空格或下方向键 |
| 上一首和下一首 | 左右方向键，长按可在支持的界面定位 |
| 保存设置 | 主菜单下方的「保存设置」或 Ctrl+S |
| 锁定和解锁 | 顶部 Hold 开关或 H，每次切换一次 |
| 深睡后唤醒 | 将 Hold 拨到锁定再解锁 |
| USB | 等固件启动后点击下方的「连接 USB 线缆」。在 Windows 安全弹出该虚拟 iPod 后，点击断开 |

普通启动无需安装 USB 驱动。需要 Windows 挂载时，按 [usbip-win2 官方发布页](https://github.com/vadimgrn/usbip-win2/releases) 安装签名的 x64 UDE 驱动和命令行工具，默认路径为 `C:\Program Files\USBip\usbip.exe`。固件先识别线缆，Windows 随后枚举设备和挂载卷。写入期间请保持连接。系统提示格式化时先取消，检查磁盘配置和存储日志。

同步音乐请使用能更新 iPod 曲库的工具，仅复制音频文件通常不会更新索引。便携版使用软件 ATA 后端，外部 8051 固件仍属于开发版。视频由固件调用模拟的硬件接口并由 FFmpeg 辅助解码，详见[设备说明](docs/DEVICE-NOTES.md)。

## 原开发版

已有旧曲库的用户可以继续双击 `bin/iPodClassic7.exe`。保留 `paths.local.json`、原只读底盘、`userdata` 和 `backup`。使用 `python -B verify_delivery.py` 校验开发环境安装，便携版的校验和列于包内 `SHA256SUMS`。

## 运行数据

- `userdata` 保存个人虚拟盘与设备配置。每块盘只允许一个写入者。程序完全退出后再整目录备份，连同 SQLite 旁文件一起保存。
- `runs` 保存最近五次正常关闭的运行日志。未正常退出的会话、修改过的日志和不认识的文件不会自动删除。普通使用不截图。自动验收截图按内容和路径核对，只滚动保留最近四张。
- `history` 如果存在，保存本机升级前的历史调试材料。它不参与运行或编译。

启动失败时先看当次运行的 `events.jsonl`、`backend.log` 和 `qemu.log`。USB 的连接、移除和协议状态保存在当次 `usb-session-*` 子目录中。这些文件可能含本机路径和设备信息，分享前先脱敏。
