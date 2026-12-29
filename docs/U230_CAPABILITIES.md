# U230 公共 RF、设备时间与参考能力

更新：2026-12-28。此页描述可选 RF、时间、参考及流能力查询接口。公共 RX/TX 流使用 [Device 指南](U230_DEVICE.md)；匹配的 bit/驱动和已测范围见[当前状态](U230_STATUS.md)。

## 查询与所有权

公共头：[DeviceCapabilities.hpp](../include/sdr/api/DeviceCapabilities.hpp)。

```cpp
#include <sdr/api/DeviceCapabilities.hpp>
using namespace sdr::api;
auto device = Device::makeDevice("U230", "0");
auto* caps = queryU230Capabilities(*device);
if (!caps) throw std::runtime_error("device has no U230 capability interface");
```

返回指针借用 device 生命周期。旧 E-series/M300 返回 nullptr，明确不支持这组 U230 扩展；不会进入 E-series clock-reference 枚举。后端始终只持有一个 U230ControlDevice、一份设备独占租约、一份 no-OS 上下文。构造本身仍然仅核验身份，**不初始化 RF/改变参考源/启动 IQ DMA**。

## RF 初始化与配置

普通应用可直接调用 `device->setSampleRate(hz)`，无需手动初始化。只读查询 `caps->getSampleRateRange()` 返回当前镜像的 Hz 范围和步进。R1 单通道支持 2.084–122.88 MS/s，步进 1 kHz；用法见 [原生采样率设置](U230_DEVICE.md)。以下完整配置示例和普通 RF 参数范围适用于 2R 镜像。

```cpp
caps->initializeRf(); // 显式初始化 + 四分量 PN 正/负向校验；默认 DAC zero/89.75 dB
U230RfConfiguration rf = caps->getRfConfiguration();
rf.sample_rate_hz = 30720000; // 两路 RX/TX 共用
rf.rx_lo_hz = 2400000000ULL; // 两路 RX 共用
rf.tx_lo_hz = 2400000000ULL; // 两路 TX 共用
rf.rx_bandwidth_hz = rf.tx_bandwidth_hz = 20000000;
rf.rx_gain_db = {{20,25}}; // 有符号、每物理通道独立
rf.tx_enabled = false;   // 所有四个 DAC lane 保持 zero
rf.tx_attenuation_mdB = {{89750,89750}};
rf = caps->configureRf(rf); // 返回实际 no-OS/寄存器读回的应用配置
```

- 初始化后的增益是实际 no-OS 初始化结果，不承诺等于结构体默认值20。Task2 实板曾读到71/71，显式配置后为20/25。
- 标称 envelope：整数采样率2083334..61440000 Hz（当前 FIR bypass）；RX LO 70 MHz..6 GHz、TX LO 47 MHz..6 GHz，no-OS接口2 Hz量化；带宽200 kHz..56 MHz。不是全范围 RF 性能或所有速率实板签核。
- RX gain全局包络−3..77 dB，实际可用范围还随LO变化，由no-OS检查。TX attenuation为0..89750 mdB、250 mdB步进。
- `tx_enabled=false`控制DAC zero，允许预先编程衰减且不隐式切换DMA；默认和故障恢复静音使用89750 mdB。设置`tx_enabled=true`才选择DMA，调用方须明确管理发射安全。本轮板测未启用它。
- 公共 `Device` 的 `configureRf()` 支持流运行中修改 LO、RX/TX 带宽和共享采样率。保持同一增益表且无需 TX 正交校准的小幅 LO 调整保持 DMA 运行。跨增益表、触发 TX 校准、改变带宽或采样率时，IQTAXI 先结算 DMA，再使用原 streamer 恢复收发。RX 会在新一段样本前报告 `RX_FIFO_FLAG_DISCONTINUITY_BEFORE`。完全修改 RF 端口、DAC 源等路径设置需预先结束流。
- 普通 setter 复用现有 PHY；初始化执行数字接口校验。当前 FIR bypass 采样率切换复用初始化选出的 LVDS 延时，核对延时寄存器及实际 RX/TX 采样率；不代表已验证所有采样率和温度下的信号裕量。
- getter从当前phy/寄存器读取，不用统一后端缓存冒充硬件状态。带宽是no-OS已应用校准值的报告，不是模拟带宽测量；PLL lock、数字校准也不是天线口/空口性能验收。
- 配置或读回失败会令RF控制器不再ready，时间换算失效，并**尽力**选择DAC zero/最大衰减；总线失效时静音也可能失败，日志会报告RF_MUTE_FAILED，不能假定安全或自动继续。需要检查硬件，并显式初始化恢复，不能返回旧缓存假成功。

### 兼容旧 Device RF 方法

`getSampleRate/setSampleRate` 与两方向频率复用上述全量配置路径。每路增益/衰减的 setter 走独立控制路径。新会话中先调用 `setSampleRate()` 或显式 `initializeRf()`，再使用其余 RF 方法。通道为 0/1，越界在改硬件前拒绝。

旧`Device::get_rx_gain`为uint32，负增益会抛range_error；旧TX attenuation以**整数dB**传入/返回，分数dB读回（含默认89.75）抛range_error，不能静默截断。`queryU230RxGainControl()` 与 `queryU230TxAttenuationControl()` 提供逐通道的有符号 dB 和 milli-dB 控制，普通级别更新无须为此重开 DMA。带宽和端口通过 `configureRf()` 设置。每个方向的 LO 由该方向两路共用，RX、TX LO 可分别设置。

带宽和采样率切换期间，原 streamer 句柄可继续使用，阻塞读写可能返回 0，应用可重试。`U230TxStreamer::playback_report()` 返回最后一段硬件会话的 tick 和计数，`total_played_samples()` 汇总自应用启动 TX 以来各段已结算的播放数。采样率变更会更新配置代次。普通 2R 需要重新设时；R1 变速后自动从 0 建立新时基。

## 时间上下文、代次与单位

```cpp
caps->setTimeNow(0); // 必须停流、排空并释放armed状态
U230TimeContext ctx = caps->getTimeContext();
if (!ctx.rate_valid) throw std::runtime_error("RF changed: explicit re-time required");
uint64_t ns = u230TicksToNanoseconds(ctx.snapshot.tick, ctx.sample_rate_hz);
```

`getTimeContext()`在同一配置锁下返回冻结64位snapshot、sample_rate_hz、configuration_generation、rate_valid。snapshot包含tick、epoch、last_pps_tick/count/valid、source、armed、persistent applied record。未初始化可读**原始tick**，但rate=0/valid=false，不能转换秒/纳秒。

- tick是每通道采样时刻，不是PCIe拍/DMA完成/主机时间/UTC。1R1T与2R2T不会改变单位。换算检查溢出、向零取整。
- 显式初始化、变速、RF 故障会使旧时基失效。R1 首次通过 `setSampleRate()` 初始化或后续实际变速时自动调用立即设时；显式 `initializeRf()` 及普通 2R 变速后需自行设时或确认下一 PPS 已应用。
- 不能用新sample_rate解释旧时间戳；应用存档应同时存rate、epoch和配置代次。
- `Device::getTimeTicks()`返回原始当前设备tick；`setTimestamp(tick,0)`为立即设时，mode1为下一PPS armed（不是已执行），其他mode拒绝。需确认应用结果时必须使用下述token接口。

## RX 首样本时间元数据

通过 `queryU230RxStreamer(*rx)` 获取可选接口。`recv_with_metadata()` 随样本返回本次读出的 `first_tick`、会话采样率、FPGA `epoch` 和主机会话代次。启用 `one_packet` 时，接口同时返回片段偏移和剩余片段标志。

时间基准在 RX ARM 的同一控制事务中采集。同一次读取中的 tick 已计入包内偏移。变速后检查新会话的 `rate_valid`，若无效须停流设时后再起流。零样本返回将清空元数据，间断事件仍通过 `flags` 报告。时间服务缺失时仍可读取原始 tick。旧 FIFO 接口保持原有行为。

`queryU230RxTimedStart(*rx)` 提供独立的预约接口 `start_at(tick)`。在已设时且空闲的 RX streamer 上，可在 FPGA 当前 epoch 内预约未来四秒内的首样本 tick。成功返回表示已 ARM。可以在目标 tick 前通过现有 STOP 取消。会导致 DMA 重启的 RF 改动在预约期间会被拒绝，首个已校验的数据批次入队后可照常调参。

## PPS应用、取消与参考源

通过 IQTAXI `Device` 打开的 U230 可直接调用 `queryU230Capabilities(*device)`，在同一个设备会话中查询和切换参考源。

```cpp
auto device = Device::makeDevice("U230_PCIE", "0");
auto* caps = queryU230Capabilities(*device);
if (!caps) throw std::runtime_error("U230 reference control unavailable");
const auto sources = caps->getClockSources();
const auto current = caps->getClockSource();
// 切换前停掉并排空 RX/TX。
caps->setClockSource(U230ClockSource::Internal);
const auto status = caps->getReferenceStatus();
const auto time = caps->getTimeContext();
```

```cpp
// 以下示例会改变参考配置，仅在收发停止/清理完后执行。
U230ReferenceConfig reference;
reference.clock_source = U230ClockSource::GpsPps;
reference.mode = U230ReferenceMode::MeasureOnly; // 不驱动DAC环路
caps->setSyncSource(reference, U230PpsSource::Gps);
auto plan = caps->armTimeNextPps(0);
try {
    auto applied = caps->waitTimeApplied(plan, std::chrono::milliseconds(1500));
    // 校验的是persistent applied tick/epoch/count，不是普通PPS计数或DMA。
    (void)applied;
} catch (...) {
    caps->cancelTimeNextPps(); // 等待超时/取消不会自动撤销硬件armed
    throw;
}
auto last = caps->getTimeLastPps(); // 所选source尚无事件时明确抛错
```

- `U230TimePlan`包含硬件application token、配置代次、主机会话request_id。取消后以相同tick重新armed，也不能让旧token误认新请求；跨设备/重新打开/序列化后复用无效。硬件ABI不变。
- `armTimeNextPps`只等待ARMED ACK。无PPS会一直armed并阻止新流/改RF/改source。等待timeout/回调cancel只终止等待；必须显式cancel硬件，且cancel不能撤销已发生的load。
- wait不持有配置锁跨轮询，另一个线程可取消。负timeout/无效参数拒绝；已取消、被替代或旧配置代次的plan明确拒绝。
- Clock source / time source独立枚举，由CSR能力实际发布。当前clock为Internal/GpsPps/ExternalPps，无External10MHz；time为Disabled/External/Gps/Internal。未来10MHz只在板级接线、能力发布并验收后可用。
- `setClockSource()` 切换时保留 PPS 时间源，读回参考源，并用当前设备 tick 建立新的 FPGA 时间基准。非 `Internal` 源默认使用 `Automatic` 模式。重复选择当前源保留参考环路和时间基准。若参考源已切换而时间装载失败，同一会话可重试完成装载。UHD 后端调用同一个原生接口。
- `setSyncSource()` 可独立选择 PPS 时间源和 `Disabled`、`MeasureOnly`、`Automatic`、`Manual` 环路模式及参数。由调用方立即设时，或在下一 PPS 设时并确认执行。
- 外部参考的实际锁定可通过 `getReferenceStatus()` 或 `waitReferenceLocked()` 查询。检查 `control_locked`、`source_present`、`reference_clock_alive` 和 `holdover`。超时或取消等待保留当前参考配置。
- GPS PPS不是UART UTC/fix，内部PPS不是绝对参考；PPS事件、控制环lock均不等于RF相干。last_pps保留已定义去毛刺延迟，不在软件平均或backdate。

## 流能力查询

```cpp
auto stream = caps->getStreamCapabilities(); // 只读；不初始化RF、不分配/启动IQ DMA
// finite_* / timed_* 是专用 U230ControlDevice 有限API的CSR前提，不是Device通用streamer。
const bool rx_csr_candidate = stream.finite_rx && (stream.rx_features & 0x4000);
const bool tx_csr_candidate = stream.tx_source_stop;
// 只作 CSR 诊断；公共流构造和启动还要求匹配的主机库与驱动 ABI。
```

`2052203c` 与匹配驱动/库已有包对齐连续双工和有界 STOP 的实板证据。兼容字段 `generic_streamers`、`bounded_stop`、`continuous_rx/tx`、`dma_cancel` 在当前解码器仍保守返回 `false`；不能单凭它们否定已验收的分方向公共接口，也不能根据 CSR 位断言主机 ABI 已匹配。用 `get_rx_stream()`、`get_tx_stream()` 构造对应方向并处理构造或启动错误。`arbitrary_tail` 未开放，真实 TX DMA 结算超时仍待验收。未知 CSR 版本不猜兼容；缺 bank 只接受 BAD_ADDRESS，AXI/传输/协议错误上抛。查询不代表当前 idle、RF 已初始化或 ring 可分配；故障后不能仅凭能力位重新启动。可选接口需匹配头文件和运行库。


低层取消、CSR 特性与通用兼容字段是不同能力。故障后不能仅凭能力位重启。
最新定时连续流和实板范围见 [LTE 检查点](U230_LTE_20261216.md)；
历史接口审计保留在 `verification/u230/`。
