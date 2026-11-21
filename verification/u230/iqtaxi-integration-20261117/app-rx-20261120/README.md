# U230 接入上位机应用实板记录

日期为 2026-11-20。沿用板上归档 `20522038`，驱动 srcversion `D79C47961059634FF56A49B`，`sg_chunk_dw=1024`。本轮使用本地构建的 IQTAXI 和 SoapySDR 模块，无 FPGA 下载和系统库安装。实板命令见 [接入文档](../../../docs/U230_SOAPYSDR.md)。

- [SoapySDR](board-rx.log) 在 4 MS/s 下按 mask 1/2/3 各测 CS16 和 CF32，每种组合重启一次。12 轮各读取 50,323 样本/通道，验证跨包时间连续、运行中关闭、共享 LO 与独立增益。运行中改频请求 101 MHz，实际读回 100,999,998 Hz，随后重新收到带时间戳的数据。
- [GNU Radio](gnuradio.log) 的 `osmosdr.source` 连接 `head` 和 `vector_sink_c`。参数为 `numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0`，100 MHz、4 MS/s，实际收到 100 万个有限幅值的复数样本并退出流图。
- Gqrx v2.17.5-4-g25fdbb5 使用临时配置和 offscreen Qt。由 localhost 远控 [启停、调谐和录音](gqrx-retune-client.log)。WFM 解调记录 [2.304 秒、48 kHz 的非零 WAV 数据](gqrx-wave.log)。验收范围为应用接收和解调数据链路，未评估特定电台的音质或灵敏度。
- 离线 CTest [U230 ON](ctest.log) 17/17，[U230 OFF](disabled-ctest.log) 12/12。OFF 的 `libsdr_driver` 无 libv3pcie 依赖。
- [板卡收尾](final-state.log) 读回 `MODE_READY`、RX/TX idle、四条 DAC lane 为零源、BIST/回环关闭。驱动引用计数回到 0。

硬件发布门槛见 [DMA 超时与时序记录](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/dma-settle-timing-20261120/README.md)。应用短测不替代满速和主机压力长测。
