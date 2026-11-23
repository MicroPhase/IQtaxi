# IQTAXI 公共 TX 实板回归，2026-11-21

板上使用归档 `2052203c`，FPGA / PCIe 基线 `c3b65b7eec0213f930f8b1b75d830fbad32621d4`，模块 srcversion `D79C47961059634FF56A49B`，`sg_chunk_dw=1024`。IQTAXI 采用分支 `codex/u230-iq-stream` 上本轮 TX 工作树。使用同源 `libv3pcie`，没有重新下载 bit。\
[实板结果](board-summary.log) · [U230 开启构建 CTest](ctest-on.log) · [U230 关闭构建 CTest](ctest-off.log)

- 专用排空接口在 AD9361 数字回环中跑完三种 mask 和 5、37、4133 个包，比较逐样本数据、首末 tick 和尾部零样本。最终版重新核对 mask 3 的 5/4133 包，并复跑旧 STOP 接口的三种停止顺序和两种单侧重开。
- 公共 `Device::get_tx_stream()` / `get_rx_stream()` 共用设备租约。三种 mask × 三种 STOP 顺序共 9 组在 61.44 MS/s 通过。每组发送 4133 包，TX 先停时追加同一 RX 会话内的 5 包发送。RX 先停用例在关闭 TX 前停止并重开 RX。
- 双通道公共收发发送 1,200,000 包，每通道实际播放 612,000,000 样本，持续约 9.961 s。RX 记录 615,398,640 个样本时刻、0 次间断事件。公共层实板用例维持 DAC 零源与最大衰减，TX 以 FPGA 播放结算计数和首末 tick 核对，样本值由单元测试及专用回环分别校验。
- 三次在公共 TX 供给 1024 包后停止供数，保留了 FPGA 进入欠载时的清理前快照，三次均在 407,999 个已播放样本时刻后故障。应用收到错误，RX 继续运行且测试记录 0 次间断。重开 TX 后仅播放新提交的 5 包。最终读回收发空闲、DAC 零源、BIST 和回环关闭。

## 复测公共收发

从 IQTAXI 项目的根目录运行。确认 `/dev/v3pcie` 空闲，使用匹配的驱动与库。用例自动初始化 AD9361 到 61.44 MS/s，保留 DAC 零源。

```bash
pcie=/home/wcc/wcc_demo/pcie_worktrees/u230-sdr
build_dir="$PWD/build/u230-app-rx"
export LD_LIBRARY_PATH="$pcie/driver:$build_dir/src/driver:$build_dir/src/core"
source_dir="$PWD/verification/u230/iqtaxi-integration-20261117/app-tx-2052203c-20261121"
c++ -std=c++17 -O2 -pthread -I"$PWD/include" "$source_dir/native-duplex.cpp" \
  -L"$build_dir/src/driver" -L"$build_dir/src/core" -lsdr_driver -lsdr_core -o /tmp/u230-native-duplex
for mask in 1 2 3; do
  for order in tx-first rx-first both; do
    /tmp/u230-native-duplex --run "$mask" "$order" || exit 1
  done
done
/tmp/u230-native-duplex --run 3 tx-first 1200000
/tmp/u230-native-duplex --run 3 starve 1024
```

真实 TX DMA 结算超时和历史间歇欠载仍单独跟踪。这里的供数中断是应用注入，专用源包播放测试与公共应用队列阶段分别留有证据。任意样本尾包仍需 FPGA/驱动协同验证。

## SoapySDR 和 GNU Radio

在匹配驱动与 `libIQTAXI_U230.so` 环境下以 `tx_mode=muted` 打开同一设备。SoapySDR 在 4 MS/s 下通过六组配对通道与格式组合。每组同时启用 RX 和 TX，核对分段写入、完整包结算、半包报错、对侧持续运行及重开。双通道持续用例通过 Soapy 写入每通道 4,177,920 个样本，FPGA 播放回读一致。RX 在整个播放及排空期间连续读取，TX STOP 后时间戳继续前进。RX 既有十二组和运行中改频测试继续通过。GNU Radio 用 `gr-osmosdr` sink 输入 4,177,920 样本，插件日志中的 FPGA 播放回读为 4096 包、4,177,920 样本。最后检查 DAC 零源及收发空闲。

[Soapy TX](soapy-tx.log) · [Soapy RX 回归](soapy-rx-regression.log) · [GNU Radio TX](gnuradio-tx.log) · [最终板卡状态](soapy-after.log)

```bash
export SOAPY_SDR_PLUGIN_PATH="$build_dir/soapy-plugins"
export SOAPY_SDR_LOG_LEVEL=DEBUG
/usr/bin/python3 "$source_dir/soapy-tx.py"
/usr/bin/python3 "$source_dir/gnuradio-tx.py"
```
