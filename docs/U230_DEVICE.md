# U230 IQTAXI 统一设备入口

更新：2026-12-28。统一设备入口支持公共连续 RX/TX。应用接入见 [GNU Radio 原生块](U230_GNURADIO.md)与 [SoapySDR/Gqrx](U230_SOAPYSDR.md)。原有 `U230ControlDevice` 专用 API 和示例继续可用。

## 打开设备

```cpp
#include <sdr/api/Device.hpp>
#include <iostream>

int main()
{
    auto device = sdr::api::Device::makeDevice("U230", "0");
    std::cout << device->get_profile().product << ' '
              << device->get_profile().transport << '\n';
} // 释放会话和设备独占锁
```

- 名称支持 `U230`、`U230_PCIE`；不借用 M300/XDMA 名称。
- 地址是十进制非负 FPGA ID；空字符串选择0，`"000"`规范化为`"0"`。拒绝符号、空白、十六进制、路径、嵌入NUL和超过int范围的值。
- 语法校验不等于设备存在。当前libant_pcie支持的ID槽位由其NUM_FPGAS限制（本机0..4），实际设备由驱动probe分配第一个空槽；不从PCIe BDF推导ID。
- 成功构造必须通过GET_INFO的product/协议/nonce及control+LOCAL能力检查。BUILD_ID只记录身份，不替代能力协商。
- 一个对象持有一个U230ControlDevice，不先探测再重复打开，不初始化AD9361、不改变PPS/时间/参考设置，也不提交IQ DMA。
- 同ID不同别名/不同前导零地址共用现有ID级独占锁。忙时抛出错误，不覆盖对方会话。

当前profile给出product=`U230`、transport=`pcie`、frontend=`AD9361`及no-OS标称RF范围（非全范围实板签核）。首次设置采样率可直接初始化 RF；公共时间/参考source/status/token与真实RF配置用法见[能力接口说明](U230_CAPABILITIES.md)。Device `set_channel_enable()` 和 DMA mode 选择仍不支持。

## 用 Device 设置采样率（Linux PCIe）

只需要 `Device.hpp`。参数单位为 Hz，RX/TX 共用一个实际硬件采样时钟。首次设置会同步初始化 AD9361、校准并检查 PN，默认发射静音。仅打开 Device 或查询能力不会初始化 RF。需要自定义初始 LO、带宽等参数时，仍可先用 `initializeRf(options)`。

```cpp
auto dev = sdr::api::Device::makeDevice("U230_PCIE", "0");
dev->setSampleRate(30'720'000);  // 本例为 R1 镜像，默认 RX1
const auto hz = dev->getSampleRate();
auto rx = dev->get_rx_stream();
rx->set_stream_rx_start();
// 接收一段 IQ 后，直接在同一个 Device 上变速
dev->setSampleRate(122'880'000);
// 继续用 rx 读取；按下文处理段边界
rx->_stop();
```

可选：在设置前用 `#include <sdr/api/DeviceCapabilities.hpp>` 和
`auto range = sdr::api::queryU230Capabilities(*dev)->getSampleRateRange();`
读取 `minimum`、`maximum`、`step`（均为 Hz）。通用程序应先判断能力指针非空。

| 已加载的 FPGA | 速率输入 | 步进 | 通道 |
| --- | --- | --- | --- |
| 普通 2R | 2,083,334–61,440,000 Hz | 1 Hz | 按能力选择，最低档读回可能为 2,083,333 Hz |
| R1 只收 / R1 双工 | 2,084,000–122,880,000 Hz | 1,000 Hz | 物理通道 0，模拟带宽 56 MHz |

- R1 镜像在 61.44 MS/s 及以下使用原生分频，高于此值使用半速时钟加 HB2 旁路。两种速率使用同一 bit，不用重新枚举。降速后仍为单通道；2R2T 须使用普通镜像。输入越界、非整数或不符合步进时抛出 `std::invalid_argument`，不会四舍五入或停掉运行中的流。不要用 `rx->set_sampleRate()` 配置硬件。
- 重复设置相同采样率不重启。实际变速会结算 DMA 并恢复原来的流；切换期间存在短暂停顿。使用 `recv_with_metadata` 时，收到零样本且 `flags == sdr::api::RX_FIFO_FLAG_DISCONTINUITY_BEFORE` 表示间断，下一批数据开始新段。按新段的 `sample_rate_hz`、`timebase.epoch` 和 `first_tick` 计时。其他零返回可能是超时或停止。
- R1 的首次自动初始化和实际变速会从 tick 0 建立新时基。定时 RX 已预约但未开始时不能变速，定时 TX 请先结束 burst，变速后按新时基重新安排。RF 故障需要显式恢复，不能用普通设置操作清除。
- [原生示例](../src/example/u230/u230_sample_rate.cpp) 不依赖 UHD。以下命令在 IQTAXI 根目录执行，第二行只查询，第三行针对 R1 逐段接收并校验时间戳：

```bash
cmake --build build --target u230_sample_rate
build/src/example/u230_sample_rate
build/src/example/u230_sample_rate 3840000 30720000 61440000 61441000 122880000 3840000
```

### 统一镜像的物理模式切换

`getStreamCapabilities().unified()` 为真时，复位默认 Dual（2R2T），
`getSampleRateRange()` 返回当前物理模式的范围。显式选择 Single（1R1T）
后，可使用同一组流句柄在 61.44 MS/s 两侧切速。全新 Device 首次直接
请求超过 61.44 MS/s 的有效速率时，`setSampleRate()` 也会选择 Single。
已初始化的 Dual 不会静默丢弃第二路；先停止并释放所有 RX/TX 句柄再切模式。
切换会重做校准、静音 TX、从 tick 0 建立新 epoch，并重置 RF 配置。

```cpp
using namespace sdr::api;
auto dev = Device::makeDevice("U230_PCIE", "0");
auto* fmt = queryU230PhysicalModeControl(*dev);
auto* caps = queryU230Capabilities(*dev);
if (!fmt || !caps || !caps->getStreamCapabilities().unified())
    throw std::runtime_error("unified U230 bit required");
U230Ad9361Options opt;
opt.sample_rate_hz = 61440000;
fmt->initializePhysicalMode(U230PhysicalMode::Single, opt);
dev->setSampleRate(122880000);
dev->setSampleRate(30720000);  // 仍为物理 Single
fmt->initializePhysicalMode(U230PhysicalMode::Dual, opt);
// 新建流后，双路使用 rx->set_rx_enable_chan(3) 和 U230TxStreamer::set_channel_mask(3)。
```

硬件短测：构建下方同名目标并执行 `build/src/driver/u230_r1_native_rates --unified`。
同一个 Device 先跑 Dual 静音收发，再用 Single 内部数字回环核对每一个样本，
最后回到 Dual。Dual 模式检查两个接收通道、定时播放计数及末 tick，不做射频环回。

### 允许缺口的连续流（实验）

在创建流之前设置以下环境变量。默认都是 `strict`，不改变原有严格时间戳校验。
仅按当前模式的 CSR v2 能力开启；切模式后重新查询 `getStreamCapabilities()`。
旧镜像没有对应能力时显式请求将失败，不自动退化成其他模式。

- `IQTAXI_U230_RX_CONTINUITY=elastic`（`rx_features & 0x40000`）：
  仅用于 Device 连续 RX。FPGA 没有可用包槽时跳过采样，恢复后从真实 tick
  开始新包。与应用队列溢出一样，读取会在缺口前结束，随后一次返回 0 和
  `RX_FIFO_FLAG_DISCONTINUITY_BEFORE`，下一次返回恢复数据。在同一 epoch
  内用新包首 tick 减去上段末 tick 再减一，得到每通道缺失样本数；不一定整包。
  首包、序号、方向、DMA 完成错误和无标记时间跳变仍严格校验。有限采集不启用。
- 对允许缺口的 61.44 MS/s Dual 双通道定时实时 RX，未指定批量上限、
  等待预算或毫秒对齐时，实验性采用 128 包/DMA（16 包对齐）。原严格
  模式仍为 121；显式 `IQTAXI_U230_RT_RX_MAX_PACKETS` 等配置优先。
  这来自相同总线样本率下 R1 的批量对照，尚不证明已消除 PCIe 停顿根因。
- `IQTAXI_U230_TX_CONTINUITY=elastic`（`tx_features & 0x400`）：
  首样本按指定 tick 启动，以后只按顺序供数，不再给每次发送指定时间戳。
  缺后继包时 DAC 补零，实际播放顺延。完成有序 EOB 后，
  `playback_report().last_tick - first_tick + 1 - samples_per_channel`
  是每通道断供补零数；末包填充已包含在播放计数里。固定 +4 ms 的 LTE
  收发须用严格模式。
- Linux 诊断可在创建设备前设置 `IQTAXI_U230_RING_TRACE=1`，释放设备时
  输出每方向提交/回收超过或等于 2 ms 的最长调用（排除首次定时回收等待），
  包括单调时间、线程 CPU 时间和上下文切换数。诊断有额外系统调用开销。

### 双通道 SC16 吞吐与诊断

在支持 SSE2 的构建中，双通道 SC16 每次交织或拆分四个复样本时刻；
不足四个时刻的尾部仍按标量处理。对于已启用实时 TX 且设置首 tick 的流，
`IQTAXI_U230_RT_TX_POLICY=batch` 或 `feedback` 允许一次写入至少 510 个
样本/路时在锁外组装数据，DMA 线程可以继续取走已经发布的包。
只有完整包或 EOB/STOP 时补齐的尾包才能提交。默认策略仍为 `legacy`。

设置 `IQTAXI_U230_LATENCY=1` 后，检查以下统计：

- `U230_TX_RUN_MAX_GAP`：首 10 ms 的样本之后，相邻两批提交结束之间的
  最大间隔。四段耗时分别为开始填充前（含回收等候）、填充、提交前、
  提交调用。锁等待和数据等待属于填充过程，不再重复相加。
- `U230_RX_DMA_SUMMARY`：队列正常排空后汇总 DMA 收到的 FPGA 缺口标记、
  缺失 tick 及最大缺口的恢复位置。时间是主机回收该批的单调时间。
  `stop_canceled` 只统计 STOP 后零字节的取消完成项。
- `U230_TIME rx_delivered` 的 `dropped_packets` 是应用队列满时丢弃的包；
  `gaps` 是应用读取时遇到的边界。统计区间和粒度不同，不能直接相加。

### 同一个 R1 bit 的双工验证

在 R1 双工镜像 `52314403` 上，可执行下列[硬件回归](../tests/u230_r1_native_rates.cpp)。程序只选择 AD9361 内部数字回环，TX 保持 89.75 dB 衰减。单个 Device 复用 RX/TX 句柄，在每段 EOB、STOP 后变速。按新时基的偶数 tick 调度下一段，逐点核对 261,117 个有效复样本、3 点补零和 FPGA 首末播放 tick。仅接收镜像 `52315802` 无 TX 数据通路，不能运行这项测试。

```bash
cmake --build build --target u230_r1_native_rates
build/src/driver/u230_r1_native_rates
```

这里的 122.88 MS/s 是单个物理通道的复样本率。当前 LVDS 时钟为单通道采样率的 2 倍、双通道每路采样率的 4 倍。现有 245.76 MHz 时钟预算对应 1R1T 最高 122.88 MS/s、2R2T 每路最高 61.44 MS/s。R1 的两个 SC16 是同一路相邻时刻，不是两路同步数据。模拟带宽与时钟是不同参数；变速不自动调整模拟带宽。

## 公共连续收发

- 同一个 `Device` 通过 `get_rx_stream()`、`get_tx_stream()` 各取一个方向的流，共用设备租约。停流时配置物理通道 mask `1`、`2` 或 `3`；双工必须同 mask、同采样率。使用匹配的 bit、模块和用户库，由运行时能力/ABI 决定能否启动。
- RX 支持按应用请求拆拼，首样本 tick 属于实际返回的数据。CS16 保留 12 位 ADC 符号扩展，CF32 的 I/Q 分量除以 2048。时间基准和代次见[能力说明](U230_CAPABILITIES.md)。
- 公共 TX 接收按通道分开的 CS16/CF32 缓冲区，支持任意长度分片，由 IQTAXI 跨调用组包。`get_max_num_samps()` 返回每通道包大小：单路 1020、双路 510。处理短写，从返回的样本偏移继续；`queryU230TxStreamer()` 提供 `set_start_tick()`、`send_for_with_metadata()`、`send_for()`、通道设置和 `playback_report()`。写入返回的是主机接收数量，正常 STOP 后的报告才用于核对 FPGA 播放样本数和首末 tick。
- EOB 或 STOP 会给末尾不足一包的样本补零，并把补零计入硬件播放校验；不声称精确任意长度有限突发。真实 RX DMA 结算超时后的同代次取消已实测；TX 断供恢复有证据，但真实 TX DMA 结算超时仍待验收。不把超时当作完成或缓冲区可用。

## 指定ID探测（内部插件辅助接口）

`src/driver/U230/u230_discovery.hpp` 提供内部辅助函数：

```cpp
namespace u230 = sdr::driver::u230;
auto result = u230::probe("0");
if (result.status == u230::probe_status::available) {
    // result.info: canonical addr、fpga_id、build_id、capabilities
}
```

这不是公共全系统枚举API。只探测显式ID（空值为0）并在返回前释放句柄；不扫描`/dev`或盲试所有板卡。状态区分invalid_address、busy、permission_denied、not_found、incompatible、transport_error，失败只返回诊断，不返回陈旧设备信息。

访问/独占锁失败通过新增 `U230AccessError : std::system_error` 区分；旧的system_error捕获方式仍适用。打开后控制DMA即便返回ENODEV/EAGAIN，也归类transport_error，不能报告为“没有设备/设备忙”，更不能自动重试或重置。


## 构建与验证

[Linux 构建和定时双工测试](U230_LTE_20261216.md)使用独立构建目录。
确保 `ENABLE_U230_PCIE=ON`，用 `ldd` 检查实际加载的原生库和插件。
更新后必须重编引用 `tx_packet_metadata` 的客户端。
Windows 构建参见 [Windows 控制台](../src/example/u230/gui_demo/windows/README.md)。

定时发送前在停流状态设置非零绝对首 tick。带时间的后续分片必须紧接
已经接受的样本；EOB/STOP 才结算末包。低延迟双工示例见
[`u230_reactive_duplex_hw.cpp`](../tests/u230_reactive_duplex_hw.cpp)。
