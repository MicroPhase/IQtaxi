# U230 PCIe 收发接入 SoapySDR

U230 的 SoapySDR 模块通过 IQTAXI 公共 RX/TX streamer 收发。SoapySDR 参数为 `driver=U230_PCIE,device=U230,addr=0`。Gqrx 的设备字符串为 `numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0`。

GNU Radio Companion 日常使用 [IQTAXI 原生收发块和示例](U230_GNURADIO.md)，不需要 SoapySDR；Gqrx 仍使用 SoapySDR/`gr-osmosdr`。

## 使用本地构建

在 IQTAXI 源码根目录执行。`pcie_driver` 指向与运行中内核驱动匹配的 libv3pcie 构建目录。

```bash
pcie_driver=/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/driver
build_dir="$PWD/build/u230-app-rx"
cmake -S . -B "$build_dir" -DENABLE_SOAPYSDR_IQTAXI=ON \
  -DV3PCIE_INCLUDE_DIR="$pcie_driver" -DV3PCIE_LIBRARY="$pcie_driver/libv3pcie.so"
export LD_LIBRARY_PATH="$pcie_driver:$build_dir/src/driver:$build_dir/src/core${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cmake --build "$build_dir" -j8
mkdir -p "$build_dir/soapy-plugins"
ln -sfn "$build_dir/src/soapysdr/IQTAXI/libIQTAXI_U230.so" "$build_dir/soapy-plugins/libIQTAXI_U230.so"
export SOAPY_SDR_PLUGIN_PATH="$build_dir/soapy-plugins"
SoapySDRUtil --find='driver=U230_PCIE,device=U230,addr=0'
SoapySDRUtil --probe='driver=U230_PCIE,device=U230,addr=0'
"$build_dir/src/soapysdr/IQTAXI/u230_soapy_rx_hw"
```

该环境用于启动 Gqrx 或显式选择 `gr-osmosdr` 的兼容流图。单独的插件目录避免重复注册机器上已安装的 UDP/M300 插件。`--find` 只核对设备身份，`--probe` 会独占打开设备并初始化 RF。默认接收速率 4 MS/s、带宽 3 MHz，DAC 保持零源。

## `2052203c` 实测组合

- FPGA `2052203c`，Linux `6.8.0-149-generic`，模块 `v3pcie` srcversion `D79C47961059634FF56A49B`，`sg_chunk_dw=1024`，以及上面 `pcie_driver` 指定的同源 `libv3pcie`。
- `--find` 和 `--probe` 可成功时，流启动仍有单独的 RX STOP ABI 检查。若看到 `query U230 RX STOP ABI: Invalid argument`，用 `cat /sys/module/v3pcie/srcversion` 核对正在运行的模块。本机已安装的 `F3A3A7D43F61B058C5FE94F` 复现了该错误。
- GNU Radio 使用 `osmosdr.source` 的设备参数 `numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0`，实测 4 MS/s、100 MHz。Gqrx 使用同一设备参数，实测接收、运行中改频至 101 MHz 和 WFM 解调录音。用当前 shell 中的库与插件路径启动相应应用。

归档实测使用了显式加载的匹配模块；重启后不要假定仍是该版本。需要重新启用上述组合时，先退出使用 `/dev/v3pcie` 的程序，确认 `sudo fuser /dev/v3pcie` 无输出，再从上面设置的 `pcie_driver` 目录加载模块。

```bash
sudo rmmod v3pcie
sudo insmod "$pcie_driver/v3pcie.ko" sg_chunk_dw=1024
cat /sys/module/v3pcie/srcversion
```

[实板记录](../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md)

## 流契约

- 一个设备会话支持一个连续 RX 流。`{0}`、`{1}`、`{0,1}` 对应 mask 1、2、3。CS16 保留 12 位 ADC 符号扩展，CF32 的每个 I/Q 分量除以 2048。每个应用缓冲区对应一个物理通道。
- 数据按应用请求拆拼，时间戳属于返回的首样本。原生 `recv_from_fifo_ticks()` 返回 FPGA 样本 tick，SoapySDR `readStream()` 返回基于该次采样率的相对纳秒。当前 Soapy 层开放的是立即激活的连续 RX，定时命令和有限突发请求返回 `NOT_SUPPORTED`。
- DMA 回调使用有界队列。队列满时丢弃无法容纳的整包，在下个有效数据段前返回一次 `OVERFLOW`，下段保留实测时间戳。普通读等待超时返回 `TIMEOUT`，DMA/设备错误返回 `STREAM_ERROR`。停止唤醒等待中的读，并通过底层 STOP 结算 DMA。
- 活动流支持 `setFrequency()`、`setBandwidth()` 和共享 `setSampleRate()`。小幅 LO 调整保持流运行。带宽、采样率和涉及 RF 校准的调谐由 IQTAXI 结算并恢复同一流句柄，RX 通过 `SOAPY_SDR_OVERFLOW` 报告样本间断。101 MHz 的实板 LO 读回为 100,999,998 Hz，源于 AD9361 内部 RFPLL 量化。
- RX 手动增益可通过 Soapy `setGain(RX, channel, gain)` 在线调整。不重开 RX/TX DMA、不改时钟或 TX 设置；每次仅写目标物理通道的 AD9361 手动增益索引并验证硬件读回。可通过原生可选能力 `queryU230RxGainControl()` 使用有符号 dB 参数。增益变化造成的模拟样本过渡不等于 DMA 丢样。GNU Radio 原生示例另有[自己的在线控件与停流边界](U230_GNURADIO.md#gnu-radio-companion)，不走 Soapy 的调谐路径。

实板短测命令（在 IQTAXI 源码根目录运行，勿与其他占用板卡的程序并行）：

```bash
SOAPY_SDR_ROOT="$(mktemp -d)" src/gnuradio/run_u230_grc.sh -- \
  /usr/bin/python3 tests/u230_soapy_live_rx_gain_hw.py --duplex
```

该测试在 1860 MHz、4 MS/s 下覆盖物理 RX1/RX2 各自单路，以及 `muted` 2R2T 在播放中更新增益。检查增益读回、对侧配置、RX 首样本时间戳连续性和正常 TX 结算。不替代长测或实发情况下的模拟性能验收。

## TX 与同设备双工

默认 `tx_mode=off`，设备只开放 RX。台架使用 `tx_mode=muted`，开放 TX `writeStream()` 并保留 DAC 零源及最大衰减。`tx_mode=rf` 选择实际 RF TX 路径，初始衰减 89.75 dB。TX gain 使用负衰减值，范围为 −89.75 至 0 dB。RF 模式下可在线调整各通道 TX 衰减。静音台架模式始终保持最大衰减。

Soapy TX 支持 CS16 和 CF32。应用可以任意分段写入，插件按每通道的 510 或 1020 个样本时刻组包。一次返回的正数是已接收的每通道样本数，短写后从对应的样本偏移重试。队列满时等待指定超时。正常停止会播完完整包。如果停止时仍有不足一包的样本，停止会结算完整包并返回 `STREAM_ERROR`。有限流图要完整播放时使用 `getStreamMTU()` 的整数倍。定时激活、突发标志和精确任意尾包当前未开放。

TX 写入留有不足一包的已接收样本时，改变任一方向的 LO、带宽或共享采样率会抛出状态错误，保留残包与原配置。同值请求可以返回成功。这个保护也覆盖原本可以保持 DMA 运行的小幅 LO 调整。应用补齐当前 IQ 包后可重试。

实板以 `tx_mode=muted` 写入每通道 170/510 个样本，三种改参被拒绝且读回值保持原配置。补齐后采样率从 4 MS/s 切到 7.68 MS/s，最终 FPGA 累计播放每通道 1020 个样本。[回归脚本](../tests/u230_soapy_tx_retune_hw.py) · [实板记录](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/uhd-timed-rx-JvyICL/soapy-green.log)

同一个 `SoapySDR::Device` 可同时建立 RX 和 TX，使用同一组物理通道和采样率。双方各用一个设备对象时，第二次打开会遇到独占租约。`U230_PCIE` 在匹配 bit 和 DMA ABI 时才开放 TX。

GNU Radio 经 `gr-osmosdr` 进行台架验证的 sink 参数为 `numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0,tx_mode=muted`。使用上文的库和插件路径。实测 4 MS/s，输入 4,177,920 个复数样本，FPGA 确认全部播放。[TX 实板记录和复测脚本](../verification/u230/iqtaxi-integration-20261117/app-tx-2052203c-20261121/README.md)
