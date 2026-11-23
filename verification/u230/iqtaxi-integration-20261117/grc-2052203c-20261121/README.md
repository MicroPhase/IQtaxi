# GNU Radio Companion 和 Gqrx 验证

2026-11-21 使用 FPGA `2052203c`、`v3pcie` 模块 `D79C47961059634FF56A49B` 及同源用户库。GRC 使用 GNU Radio 3.8.5.0，Gqrx 使用 2.17.5。实际发射端在 `Muted` 模式下运行，DAC 保持零源。

| 验证 | 结果 |
| --- | --- |
| GRC 生成的 1R1T 流图 | 4 MS/s 重建流图并运行两次，每轮 RX 读取 2,088,960 样本，TX FPGA 确认播放 2048 包、2,088,960 样本。 [运行日志](grc-1r1t.log) |
| GRC 生成的 2R2T 流图 | 相同示例的两个块均选 Both channels，为第二组端口复制 Head 和 Null Sink 连接。每通道收发 2,088,960 样本，TX FPGA 确认播放 4096 包。 [运行日志](grc-2r2t.log) |
| Gqrx | 4 MS/s 启动 DSP，运行中调谐至 101 MHz，WFM 解调，录制 2.936 秒、48 kHz 非零音频，关闭 DSP。 [运行日志](gqrx-control.log) |
| 构建与安装 | GNU Radio OOT C++/SWIG、U230 Soapy 模块一起构建，安装测试将 U230 的两个块描述、Python 模块和例程写入临时目录。 [安装日志](install.log) |
| 最终板卡状态 | RX/TX 空闲、DAC 零源、BIST 和数字回环关闭。 [读回日志](state-after.log) |

[启动与复测说明](../../../docs/U230_GNURADIO.md)
