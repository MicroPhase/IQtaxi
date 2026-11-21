# U230 PCIe 接收接入 SoapySDR

现有板卡通过 IQTAXI `Device` RX streamer 提供实时接收。SoapySDR 参数为 `driver=U230_PCIE,device=U230,addr=0`。Gqrx 的设备字符串为 `numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0`。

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

该环境也用于启动 GNU Radio 或 Gqrx。单独的插件目录避免重复注册机器上已安装的 UDP/M300 插件。`--find` 只核对设备身份，`--probe` 会独占打开设备并初始化 RF。默认接收速率 4 MS/s、带宽 3 MHz，DAC 保持零源。

## `2052203c` 实测组合

- FPGA `2052203c`，Linux `6.8.0-149-generic`，模块 `v3pcie` srcversion `D79C47961059634FF56A49B`，`sg_chunk_dw=1024`，以及上面 `pcie_driver` 指定的同源 `libv3pcie`。
- `--find` 和 `--probe` 可成功时，流启动仍有单独的 RX STOP ABI 检查。若看到 `query U230 RX STOP ABI: Invalid argument`，用 `cat /sys/module/v3pcie/srcversion` 核对正在运行的模块。本机已安装的 `F3A3A7D43F61B058C5FE94F` 复现了该错误。
- GNU Radio 使用 `osmosdr.source` 的设备参数 `numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0`，实测 4 MS/s、100 MHz。Gqrx 使用同一设备参数，实测接收、运行中改频至 101 MHz 和 WFM 解调录音。用当前 shell 中的库与插件路径启动相应应用。

本机当前已临时加载匹配的内核模块。重启后会加载系统安装版。需要重新启用上述组合时，先退出使用 `/dev/v3pcie` 的程序，确认 `sudo fuser /dev/v3pcie` 无输出，再从上面设置的 `pcie_driver` 目录加载模块。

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
- 改接收中心频率时先停止当前流并结算，写入且核对实际 LO 后重开。改频发生在新的采集段，时间戳可能跳变。采样率、带宽及增益仍在停止状态下设置。101 MHz 的实板 LO 读回为 100,999,998 Hz，源于 AD9361 内部 RFPLL 量化。
- 公共 TX streamer、Soapy TX、双工、定时激活与精确尾包仍待接入。专用底层 API 保持原有入口。
