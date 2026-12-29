# U230 简洁 2R2T GRC 历史复测

2026-11-23 台架记录，时区 UTC+08:00。从临时目录和历史内核日志归档，未重跑实板。测试加载的是系统安装的 `u230_gui_2r2t_simple.grc`，使用 GNU Radio `3.8.5.0-6-g57bd109d`、2R2T、每通道 61.44 MS/s、TX Muted。bit `2052203c`、`v3pcie` 模块 `D79C47961059634FF56A49B` 和 DAC 零源状态见[同日原生插件记录](../grc-native-2052203c-20261123/README.md)，不是每轮独立读回。逐轮退出码、环境变量、二进制哈希和板卡终态读回未随本批原始日志保存，不以当前系统状态补写。

| 轮次 | 结果 | 证据 |
| --- | --- | --- |
| 15:26 | 流图断言提前终止；同一时段内核在 `v3pcie` ioctl 的 DMA 分配路径报 `order:8` 页分配失败。不能据此判定是哪个方向/slot，或把本轮归为 TX 欠载。 | [应用](u230-simple-board.log)、[内核](kernel-extract.log) |
| 15:27 | 三个 FFT 阶段通过；RX gaps=0，accepted=played=1,477,565,370。 | [复跑](u230-simple-board-rerun.log) |
| 15:29 | 4096 阶段后报 `IQTAXI U230 RX FIFO overflow`，断言失败。这是应用队列溢出证据，不是 FPGA 溢出或同一次 DMA 分配失败。 | [应用](u230-simple-board-final.log)、[内核](kernel-extract.log) |
| 15:30 | `4096 → 32768 → 4096` 两路显示均刷新。32768 阶段 20.004 秒，RX/TX 分别为 61.4434/61.4393 MS/s；全轮 RX gaps=0，accepted=played=1,477,176,240（每通道）。 | [最终复跑](u230-simple-board-final-rerun.log) |

这里的 `accepted=played` 是应用接受数与 FPGA 播放回读之比较。内核日志另有 RX ring 非零 `errors` 计数：源码的计数也包含带错误码的取消终态，日志未逐项记录状态，不能把该计数直接当成丢包，也不能宣称驱动零错误。未覆盖真实 TX DMA 结算超时、外部 RF 发射或长时压力。离线 [CTest 最终记录](u230-simple-ctest-final.log)为 22/22；另保留[布局负例](u230-simple-layout-red.log)和[示例验证](u230-simple-examples.log)。

## 复测入口

[原测试脚本](u230-simple-board.py)用 `grcc` 编译输入流图，在 Qt 窗口中运行 2 秒、20 秒、2 秒的 FFT 切换并核对样本与播放计数。只有确认板卡空闲、匹配 bit/驱动/库、桌面可用且目标流图的 TX 模式为 **Muted** 后，才在本目录运行：

```bash
/usr/bin/python3 ./u230-simple-board.py /usr/local/share/gnuradio/examples/iqtaxi/u230_gui_2r2t_simple.grc
```

该命令是按脚本参数重建的复测方式，不是逐轮实际 shell 历史。[安装示例副本](installed-example.grc)在归档时提取，确认 `tx_mode: muted`，不能作为运行时文件哈希。工作区 GRC 可能保存用户自己的 RF 配置，不用于这批静音复测。使用 `sha256sum -c artifacts.sha256` 校验本目录归档副本。[后续验收项](https://github.com/MicroPhase/IQtaxi/blob/605a7bbae6ca8407ffd9cb1ef6b8453f441a49b2/docs/superpowers/plans/2026-11-17-u230-iqtaxi-integration.md#发布前按此顺序执行)仍开放。
