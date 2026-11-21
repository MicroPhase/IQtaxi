# `2052203c` 接入 IQTAXI 与上位机应用

2026-11-21，PCIe `0000:06:00.0` Gen2 ×4，Linux `6.8.0-149-generic`。开放式流使用 `v3pcie` srcversion `D79C47961059634FF56A49B`、`sg_chunk_dw=1024` 及 [同源库和构建产物](artifacts.sha256)。应用参数与本地插件路径见 [U230 SoapySDR 使用说明](../../../docs/U230_SOAPYSDR.md)。

| 验收项 | 结果 |
| --- | --- |
| 专用开放式双工 | 61.44 MS/s 内部数字回环，mask 1、2、3 各测同时停、RX 先停及 TX 先停。18 轮 STOP 与 12 轮对侧持续运行时的单侧重开均通过。[日志](duplex-matrix.log) |
| TX 同核压力 | 4 个负载进程与 TX 提交线程同绑 CPU 19。mask 1 在 61.44 MS/s 完成 12 轮同时 STOP 并逐样校验回环前缀。[日志](tx-contention.log) |
| 真实 RX DMA 结算超时 | 空闲 RX 源没有送出排空确认，每轮实际挂 4 笔 1 MiB 请求。5 轮均复现 1 ms、10 ms `ETIMEDOUT`，驱动保持原映射和代次，拒绝 CLOSE 和竞争者 SETUP。同代次 CANCEL 每次收获 4 个唯一取消终态并重开新代次。[超时日志](rx-stop-timeout.log) · [61.44 MS/s 恢复复测](post-timeout-duplex.log) |
| Soapy RX | 枚举和 probe 通过。4 MS/s 下 mask 1、2、3 的 CS16/CF32 各运行两次，每轮每通道读回 50,323 样本。覆盖跨应用缓冲区的连续时间戳、运行中关闭和改频后恢复。[日志](soapy-rx.log) |
| GNU Radio RX | `osmosdr.source → head → vector_sink_c` 在 4 MS/s 下读到 100 万个复数样本并退出流图。[日志](gnuradio.log) · [流图脚本](gnuradio-rx.py) |
| Gqrx RX | 独立 offscreen 配置通过 localhost 控制启停、调谐到 101 MHz 和 WFM 解调，录到 3.004 秒、48 kHz 非零音频。[日志](gqrx-control.log) |
| 软件回归 | U230 ON 18/18、OFF 12/12。[ON](ctest.log) · [OFF](disabled-ctest.log) |

旧测试按 BUILD_ID 限定普通双工 STOP。更新后由已知版本的 RX/TX CSR 能力选择测试，旧内核模块仍在 RX STOP 查询处返回 `EINVAL`。构建树消费者现在会链接 CMake 检查过的 `libv3pcie`，以免链接器回退到 `/usr/local/lib` 的旧库。[旧白名单](first-duplex.log) · [旧内核模块](installed-driver-duplex.log) · [构建树库解析](local-binary-libraries.log)

Gqrx 之后的第一次双工复测使用 `--skip-init`，当时实测采样 tick 约为 4 MHz。以 61.44 MS/s 参数排出的预约时间超过等待窗口。重新初始化 AD9361 后，RX STOP 超时和双工恢复重跑通过。[首次复测](post-timeout-duplex-wrong-rate.log) · [Gqrx 后的 tick 速率](post-gqrx-tick-rate.log) · [初始化后的 tick 速率](pre-rx-stop-timeout-tick-rate.log)

公共 TX 的下一步是让有序 TX 泵能排空应用已经交付的完整 IQ 包。当前生产者按固定 DMA 批次填充，STOP 在 SUBMIT 前可以舍弃整个未提交批次。公共接口需要区分已接收与已提交的样本，并在停止时返回播放结算结果。接入公共 TX 后，补公共双工、TX 结算超时、精确尾包和发布长测。

本机临时加载匹配驱动，保留 `2052203c`，最终 SoapySDR 枚举通过，板卡空闲且 DAC 为零源。[模块身份](final-driver.log) · [枚举](final-soapy-find.log) · [板卡状态](final-state.log)
