# U230 接入 GNU Radio Companion 与 Gqrx

## 本地构建

从 IQTAXI 项目根目录执行，驱动目录改为实际位置。插件历史验收使用 `2052203c`；当前定时流和 FPGA 配套见 [LTE 检查点](U230_LTE_20261216.md)，不能将其视作本插件重新验收。GNU Radio 通过 C++ 插件直连 IQTAXI。GRC 示例使用 PyQt5。SoapySDR 插件用于 Gqrx。[驱动与 SoapySDR 配置](U230_SOAPYSDR.md)

```bash
pcie=/path/to/ant_pcie/driver
cmake -S . -B build/u230-grc \
  -DENABLE_U230_PCIE=ON \
  -DENABLE_SOAPYSDR_IQTAXI=OFF \
  -DENABLE_GNURADIO_IQTAXI=ON \
  -DANT_PCIE_INCLUDE_DIR="$pcie" \
  -DANT_PCIE_LIBRARY="$pcie/libant_pcie.so"
# GNU Radio 3.8 SWIG；GNU Radio 3.10 使用目标 iqtaxi_python。
cmake --build build/u230-grc --target iqtaxi_swig -j8
export IQTAXI_BUILD_DIR="$PWD/build/u230-grc"
```

## GNU Radio Companion

在系统安装前，从 IQTAXI 项目根目录启动工作区版本。启动脚本会让工作区的新块定义优先于已安装的旧块定义：

```bash
./src/gnuradio/run_u230_grc.sh "$PWD/src/gnuradio/u230_gui_1r1t.grc"
```

日常使用 2R2T 时，打开 `u230_gui_2r2t_simple.grc`。它由 1R1T 示例另存而来，两路 RX 各接一个并排的 Qt GUI 综合显示，同一个基带单音源接到两个 TX 输入。工作区的 1R1T、简洁 2R2T 和新建 U230 TX 块默认使用 **RF**。运行前请确认发射频率、衰减及台架接线；纯接收或数字回归请使用 RX-only 流图或显式选择 **Muted**。已保存的流图保留各自的 TX Mode，系统安装目录不随工作区自动更新。

示例的 **RF tuning** 控件支持独立 RX/TX 中心频率、独立 RX/TX 带宽和共用采样率。输入确认或步进后自动应用，连续输入会合并。无需停止流图。小幅调频可保持 DMA 运行，带宽校准、采样率切换及需要校准的调频会在 IQTAXI 内部结算并恢复流，期间样本可能间断。采样率切换复用初始化选出的 LVDS 延时，显示和基带信号源使用应用后的采样率。自定义流图可调用 U230 RX 块的 `configure_tuning()` 配置同一双工会话。

主窗口显示 RX 频谱与 I/Q 时域波形。**RF levels** 中的 RX 增益和 TX 衰减按通道独立设置。步进或确认输入后立即在线写入并核对硬件读回，RX/TX DMA 持续运行。RX 增益范围为 `0–62 dB`。TX 衰减范围为 `0–89.75 dB`，单位步长为 `0.25 dB`。TX 为 **Muted** 时，界面将衰减固定在最大值。**TX baseband tone** 可调基带单音，**RF** 模式会把它送往实际射频路径。

旧版 `u230_gui_2r2t.grc` 单独保留供对比调试，带额外的启动对话框和 **RX1 / RX2 Compare** 页。两个版本的单路综合控件都显示频谱、瀑布图、I/Q 时域和星座图，支持在线选择 `256–32768` 点 FFT。

每路显示支路每 `524288` 个样本保留连续的 `32768` 个，送到该路综合视图（旧版另接对比页），平均送显比例保持 `1/16`。缓存预留至少两个最大 FFT 窗口，避免动态增大 FFT 后调度停滞。窗口之间有抽取间隔，时域显示只适合观察窗口内的波形；持续采集应使用 RX 原始流。

新建流图可直接使用 **IQTAXI RX Source / TX Sink**，将 **Device** 设为 **U230 (PCIe)**，**Address / FPGA ID** 填 `0`，并让双方通道数和采样率匹配。`1R/1T` 使用第一物理通道，`2R/2T` 使用两路。通用块在 GRC 生成时选定 U230 后端，仍复用同一流图内的单个 PCIe 会话；E 系列和 M300 的路径不变。U230 可将 RX 增益绑定到运行时变量；**RX RF Bandwidth (Hz)**、采样率和中心频率仅在启动时配置。RX 和 TX C++ 块通过同一个 IQTAXI Device 会话访问 U230。

安装或更新块定义后，请完全退出 GRC，再重新打开 `.grc` 并生成。只关闭流图标签页不会更新已经加载的块定义。旧块不识别 `U230_PCIE`，会回退到 `E206`，生成 `iqtaxi.tx_sink("E206", '0', ...)` 并因走 UDP 而超时。正确的 U230 示例应生成 `iqtaxi.u230_rx_source(...)` 和 `iqtaxi.u230_tx_sink(...)`。

用于连续集成的无界面静音双工回归流图仍可运行：

```bash
./src/gnuradio/run_u230_grc.sh "$PWD/src/gnuradio/u230_duplex.grc"
```

原有 **U230 RX Source / TX Sink** 保留，兼容既有流图和单独选择第二物理通道的用法。两个块使用 `complex64` 流端口。无界面示例在 4 MS/s 下使用 `Muted`，板上播放器运行且 DAC 保持零源。

- **FPGA ID** 默认选 `0`。在同一张流图中，使用相同 FPGA ID 的 RX 和 TX 共用设备会话，采样率和物理通道必须一致。
- **Physical Channels** 可选 `Channel 1`、`Channel 2` 或 `Both channels`。单通道只有一个端口，双通道的端口 0 和 1 对应物理通道 1 和 2。
- **Center Frequency** 和 **RX RF Bandwidth** 在流启动时应用。RX 增益和 **Attenuation** 可绑定到运行时变量。仅选择第二物理通道时，第一个增益和衰减控件对应第二物理通道。
- **TX Mode** 选择 `RF` 时，已连接的发射链路按设置的衰减工作。本轮采用 `Muted` 验收软件收发与硬件播放器。有限 TX 流图的每通道样本数应对齐整包，单通道 1020、双通道 510。GNU Radio 的 TX 块仅消费并提交整包。

## 满速实板测试

Qt 显示分支仅处理连续采样窗口，频谱和窗口内的时域刻度仍使用原始采样率。2R2T 的窗口与缓存配置见上文。录制或解调应接到 RX Source 的完整输出端口。

```bash
QT_QPA_PLATFORM=offscreen ./src/gnuradio/run_u230_grc.sh -- /usr/bin/python3 \
  tests/u230_grc_duplex_hw.py --seconds 60 --repeat 2
```

测试先将 GRC 流图复制到临时目录并显式设置 TX Muted，不使用日常流图的 TX 默认值。默认在 2R2T、61.44 MS/s 下运行频谱与时域窗口。验收检查 RX 时间戳连续性、实际吞吐、双端口样本计数，以及 STOP 时 FPGA 的 TX 实际播放计数。

[原生块三轮 60 秒记录](../verification/u230/iqtaxi-integration-20261117/grc-native-2052203c-20261123/README.md)与[简洁流图 FFT 切换成功及失败记录](../verification/u230/iqtaxi-integration-20261117/grc-simple-2052203c-20261123/README.md)分别归档。

## RX 间断标签

原生 U230 RX Source 在检测到间断后，为每个输出端口的第一个恢复样本添加 `iqtaxi_rx_gap`。标签值是该样本的 FPGA 原始 tick，类型为 PMT `uint64`。下游可以按标签位置分段录制或重置处理状态。连续出现的间断通知如果没有交付任何样本，会共用下一个恢复点的标签。`rx_gaps()` 仍返回检测到的间断次数。时间基准有效时，原生 RX Source 同时在首样本和间断恢复点添加标准 `rx_time`。标签包含设备整秒和小数秒。首次起流或在改速后停流重开时，流图在两方向空闲时建立时间基准。运行中改速后仍有 `iqtaxi_rx_gap`，此时暂停生成 `rx_time`，直到重开并建立时间基准。定时启动和任意长度突发另行跟踪。

在 FPGA `0x2052203c` 上用 TX `Muted` 测试了 mask 1、2、3，每轮在线将采样率从 4 MS/s 改为 7.68 MS/s。RX 恢复后各端口均收到一个标签，mask 3 两路的标签位置和 tick 一致，TX 接受数与实际播放数一致。

```bash
for mask in 1 2 3; do
    ./src/gnuradio/run_u230_grc.sh -- /usr/bin/python3 tests/u230_gr_rx_gap_hw.py --mask "$mask" || break
done
./src/gnuradio/run_u230_grc.sh -- /usr/bin/python3 tests/u230_gr_rx_gap_hw.py --overflow
```

## Gqrx 接收

将构建选项 `ENABLE_SOAPYSDR_IQTAXI` 设为 `ON` 并构建 `IQTAXI_U230` 目标，再启动 Gqrx。

```bash
./src/gnuradio/run_u230_grc.sh -- gqrx
```

在 **Configure I/O Devices** 的 **Device string** 填入下列内容。将 **Input rate** 设置为 `4000000`，点击 **Start DSP**，即可用频谱、调谐和解调功能。U230 设备使用独占租约，切换应用前结束已有流图或接收会话。

```text
numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0
```

[实板运行记录](../verification/u230/iqtaxi-integration-20261117/grc-2052203c-20261121/README.md)
