# U230 公共 RF、设备时间与参考能力

更新：2026-11-23。此页描述可选 RF、时间、参考及流能力查询接口。公共 RX/TX 流使用 [Device 指南](U230_DEVICE.md)；匹配的 bit/驱动和已测范围见[当前状态](U230_STATUS.md)。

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
- `configureRf()` 全量配置要求两个方向空闲、队列排空、错误清理、无 armed 下一 PPS；也检查 FPGA 遗留 busy/pending/错误。不能把它当作不停流 LO、采样率或带宽接口。
- 普通 setter 复用现有 PHY；初始化执行数字接口校验。当前 FIR bypass 采样率切换复用初始化选出的 LVDS 延时，核对延时寄存器及实际 RX/TX 采样率；不代表已验证所有采样率和温度下的信号裕量。
- getter从当前phy/寄存器读取，不用统一后端缓存冒充硬件状态。带宽是no-OS已应用校准值的报告，不是模拟带宽测量；PLL lock、数字校准也不是天线口/空口性能验收。
- 配置或读回失败会令RF控制器不再ready，时间换算失效，并**尽力**选择DAC zero/最大衰减；总线失效时静音也可能失败，日志会报告RF_MUTE_FAILED，不能假定安全或自动继续。需要检查硬件，并显式初始化恢复，不能返回旧缓存假成功。

### 兼容旧 Device RF 方法

`getSampleRate/setSampleRate` 与两方向频率复用上述全量配置路径。每路增益/衰减的 setter 走独立控制路径。需先通过可选接口显式 `initializeRf()`。通道为 0/1，越界在改硬件前拒绝。

旧`Device::get_rx_gain`为uint32，负增益会抛range_error；旧TX attenuation以**整数dB**传入/返回，分数dB读回（含默认89.75）抛range_error，不能静默截断。`queryU230RxGainControl()` 与 `queryU230TxAttenuationControl()` 提供逐通道的有符号 dB 和 milli-dB 控制，普通级别更新无须为此重开 DMA。带宽/端口控制仍用全量 RF 配置。每个方向的 LO 由该方向两路共用，RX、TX LO 可分别设置。

## 时间上下文、代次与单位

```cpp
caps->setTimeNow(0); // 必须停流、排空并释放armed状态
U230TimeContext ctx = caps->getTimeContext();
if (!ctx.rate_valid) throw std::runtime_error("RF changed: explicit re-time required");
uint64_t ns = u230TicksToNanoseconds(ctx.snapshot.tick, ctx.sample_rate_hz);
```

`getTimeContext()`在同一配置锁下返回冻结64位snapshot、sample_rate_hz、configuration_generation、rate_valid。snapshot包含tick、epoch、last_pps_tick/count/valid、source、armed、persistent applied record。未初始化可读**原始tick**，但rate=0/valid=false，不能转换秒/纳秒。

- tick是每通道采样时刻，不是PCIe拍/DMA完成/主机时间/UTC。1R1T与2R2T不会改变单位。换算检查溢出、向零取整。
- 每次成功RF配置推进配置代次；初始化、率改变、RF故障使rate_valid=false。显式立即设时或确认当前代次下一PPS实际应用后才能重新变为true。
- 不能用新sample_rate解释旧时间戳；应用存档应同时存rate、epoch和配置代次。
- `Device::getTimeTicks()`返回原始当前设备tick；`setTimestamp(tick,0)`为立即设时，mode1为下一PPS armed（不是已执行），其他mode拒绝。需确认应用结果时必须使用下述token接口。

## PPS应用、取消与参考源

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
- `setClockSource`非internal默认Automatic；`setSyncSource`可显式选Disabled/MeasureOnly/Automatic/Manual及DAC/环路参数。`getReferenceStatus`/`waitReferenceLocked`区分ACK与真正control_locked/source_present/reference_clock_alive/非holdover；超时/取消不重写参考源。
- GPS PPS不是UART UTC/fix，内部PPS不是绝对参考；PPS事件、控制环lock均不等于RF相干。last_pps保留已定义去毛刺延迟，不在软件平均或backdate。

## 验证范围和后续

[Task2证据](../verification/u230/iqtaxi-integration-20261117/task2/README.md)：Linux ON15/OFF10项CTest；真实factory/control/controller加外部PCIe/no-OS边界fake覆盖错误/互锁/代次。实板使用原2052201e，完成初始化PN、独立增益、共享LO、带宽设置、61.44↔30.72 MSPS及时间重新设定；30.72M tick斜率做粗核验，不当作晶振精度/PPS驯服验收。

Task2 当时未重复 GPS 长采样，也未测实际 RF 发射、全频段/全采样率、Windows 或插件。后续在 `2052203c` 上的实板和应用范围见[当前状态](U230_STATUS.md)，不是 Task2 的验收结果。

## 流能力查询

```cpp
auto stream = caps->getStreamCapabilities(); // 只读；不初始化RF、不分配/启动IQ DMA
// finite_* / timed_* 是专用 U230ControlDevice 有限API的CSR前提，不是Device通用streamer。
const bool rx_csr_candidate = stream.finite_rx && (stream.rx_features & 0x4000);
const bool tx_csr_candidate = stream.tx_source_stop;
// 只作 CSR 诊断；公共流构造和启动还要求匹配的主机库与驱动 ABI。
```

`2052203c` 与匹配驱动/库已有包对齐连续双工和有界 STOP 的实板证据。兼容字段 `generic_streamers`、`bounded_stop`、`continuous_rx/tx`、`dma_cancel` 在当前解码器仍保守返回 `false`；不能单凭它们否定已验收的分方向公共接口，也不能根据 CSR 位断言主机 ABI 已匹配。用 `get_rx_stream()`、`get_tx_stream()` 构造对应方向并处理构造或启动错误。`arbitrary_tail` 未开放，真实 TX DMA 结算超时仍待验收。未知 CSR 版本不猜兼容；缺 bank 只接受 BAD_ADDRESS，AXI/传输/协议错误上抛。查询不代表当前 idle、RF 已初始化或 ring 可分配；故障后不能仅凭能力位重新启动。可选接口需匹配头文件和运行库。

### Task3 历史对照（`2052201e`）

旧组合 RX v2/0x3e03、TX v2/0x1f，有限/定时双向和 paired_mask2 为 true；RX 源 unbounded/STOP 为 true，TX 正常源 STOP 为 false。`dma_cancel`、`bounded_stop`、`continuous_rx/tx`、`arbitrary_tail`、`generic_streamers` 均为 false。这些值不可套用到后继位流。

RF写前现在检查CSR v1和v2的遗留busy/pending/队列/错误；未知非零stream ABI拒绝变更，不再只保护v1。有限调用timeout锁存IQ故障并隔离两方向；callback必须自行及时返回，不提供强制停止/取消。析构/重开不能证明DMA恢复。

[Task3审计](../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)记录RX STOP→剩余数据不足预投递DMA的反例、TX缺STOP和所需底层契约。Task4/5/6暂停；未实现公共Idle/Prepared/...异步session，不以离线pump测试冒充有界stop验收。新构建ON16/OFF11项CTest、驱动三项离线测试、实板仅只读能力和安全状态检查见[Task3证据](../verification/u230/iqtaxi-integration-20261117/task3/README.md)。本轮未执行IQ DMA、RF配置/发射或PPS长测。

### A2.2低层扩展（2026-11-17，候选验证中）

候选2052201f新增独立BAR ring取消ABI及TX feature bit5（TX v2/0x3f）。这不是原公开流能力`dma_cancel/bounded_stop`的完整验收；现有同步API异常恢复尚未自动使用低层取消，因此这些通用能力仍为false。CMake仅在新头文件和库均提供取消符号时启用低层`getDmaRingStatus/cancelDmaRing`，旧驱动ENOTTY、旧bit EOPNOTSUPP。`abortTxAtDacBoundary`是丢弃样本ABORT、非EOB，ACK也不替代DMA结算。候选实际结果见[证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/stream-stop-ring-cancel-20261117/README.md)。

A2.2普通候选板测更新：2052201f已生成，但重复下载后BAR能力均读0xffffffff，新旧driver无法绑定，尚无新增取消实板通过证据。新driver+旧2052201e控制通过；已恢复旧bit/driver并回归mask1/2/3 RX。继续BAR观测定位，完整公共STOP与插件安全门保持关闭，最终结果见本批证据README。
