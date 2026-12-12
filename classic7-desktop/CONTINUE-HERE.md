# R142 · 2026 年 12 月 13 日

在已配置的 Windows 机器上继续打开 `bin/iPodClassic7.exe`。每个虚拟盘只运行一个可写实例。

[更新记录](CHANGELOG.md) · [操作与实测](R142-20261213.md) · [设备说明](acceptance/recovery-20261212/DEVICE-NOTES.md) · [构建方法](acceptance/recovery-20261212/BUILD.md) · [测试数据](acceptance/recovery-20261212/EVIDENCE.json) · [当前版本](WORK-STATE.json)

## 复核入口

1. 音频包由 `sm1.c` 识别当前程序，`c7_dec.c` 处理 ALAC 和 AAC。切歌时要核对实际采样率和输出长度。声音从 `acceptance/recovery-20261212/src/sm1.c` 的槽表头与 `i2s.c` 出发。检查停顿后的样本顺序时同时看 `icount.c`、`c7_budget.inc` 和 DirectSound 的播放游标。单看 DMA 供样计数可能漏掉内容重复。
2. 自然休眠需等固件的 RTC 到期并进入保留状态。检查 PMU 唤醒输入、I²C 事务边界与启动代码读取的恢复标记。
3. 视频播放分别核对 AVC 任务完成、固件选择显示平面、窗口绘制这三个时间点。合成测试可独立运行，使用个人媒体的测试请在隔离副本上完成。
4. `python verify_delivery.py` 只核对本机安装文件。源码检出后请按构建说明配置依赖。

[R141 记录](R141-20261212.md) 保留上一轮的待机与视频测试。R140 及更早的记录见 [归档说明](CLOSEOUT-20261116.md) 和 [上一版交接文档](https://github.com/gamehhh7/qemu-ipod-classic/blob/eb72a619e89d21fe475820ce0d1a0d7c07ac4bab/classic7-desktop/CONTINUE-HERE.md)。
