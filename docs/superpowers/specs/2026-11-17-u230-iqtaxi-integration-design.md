# U230 接入 IQTAXI 公共后端与应用插件设计

日期：2026-11-17。状态：用户已同意统一后端 → SoapySDR → GNU Radio 的方向，并要求同步历史文档；本文细化软件契约。现已开始实施，Task1身份/控制会话工厂接入和独立ON/OFF构建、只读板测通过；Task2公共RF/时间/参考能力已实现并完成离线及限定实板验收；Task3能力审计未通过有界停止门槛，Task4/5/6暂停；通用流及插件仍未交付。未修改驱动/FPGA或下载bit。

> **2026-11-17后继范围更新：** 用户已同意先解决底层停止/取消缺口，并明确多设备在共同硬件tick开始RX/TX。[停止、突发与多设备同步设计](2026-11-17-u230-stream-stop-burst-sync-design.md)正在书面审阅，允许后续独立修改FPGA/驱动；下文“不修改FPGA/驱动/协议”仍描述原host-only阶段，不约束新前置变更。新能力尚未实现，Task3安全门及Task4/5/6暂停状态不变。

## 1. 目标与非目标

在现有 IQTAXI 仓库中复用 U230ControlDevice、no-OS 上下文及排队 DMA，实现正式 U230 设备后端。插件只做参数、格式、时间和错误适配，不分别持有第二套硬件控制对象。

交付顺序：公共设备身份/控制 → 可验证的流生命周期和时间能力 → SoapySDR → GNU Radio。Gqrx 作为后续真实应用验收项；UHD 后续复用同一后端。srsRAN/OAI、RF 相位/延迟标定不是本阶段完成声明。

本阶段不主动重建 bit、换驱动、改 PCIe ABI、改 IQ 线上格式或使用 XDMA/DDR。发现硬件协议无法表达的能力先报告，不能擅自修改硬件。默认不发射；数字 TX 测试仅在既有明确的内部回环配置下执行，结束静音。

## 2. 设计起点源码核对与边界（Task1实施前快照）

- `src/driver/device.cpp::Device::makeDevice` 尚无 U230 分支；`include/sdr/api/DeviceProfile.hpp` 尚无 U230 profile。
- U230 专用 API 已覆盖控制、初始化、RF、时间、PPS/参考和已知包数收发。RX/TX 使用一个设备独占租约，不能由第二个进程/对象重新打开后做双工。
- SoapySDR 的设备创建/注册只有现有 UDP 和 M300 路径；现 `activateStream` 未应用 flags/timeNs/numElems，不能原样用于 U230 定时接收。
- GNU Radio 的共享 device_context 目前按 M300 判断双通道/共享模式，不能用重命名 M300 的方式接 U230。
- 现 RF LO/rate/bandwidth 主要经初始化参数设置；不能将缓存 setter 当成已完成硬件调谐。连续流、采样率范围、热调谐必须分别实测或明确拒绝。
- 当前能力和最终候选证据见 [U230_STATUS](../../U230_STATUS.md)；FPGA 侧入口见 [FPGA 状态](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/U230_STATUS.md)。

### Task1实施更新

工厂/独立后端、内部指定ID探测及U230 profile身份已实现；RF数值范围暂以全0表示未发布控制能力。尚未接入的公共RF/时间/流方法显式拒绝，不返回缓存值。新增U230AccessError区分访问/独占失败与打开后的控制传输失败，旧system_error捕获兼容。[详细证据](../../../verification/u230/iqtaxi-integration-20261117/task1/README.md)。

## 3. 公共后端边界

### 3.1 身份与所有权

新增独立 U230 设备实现，注册公共工厂名称 `U230`，兼容别名 `U230_PCIE`；不得落入 M300/XDMA 分支。公共工厂地址采用非负十进制 FPGA ID 字符串（如 `"0"`），空值规范化为 `"0"`；非法/带尾字符/溢出一律拒绝，不把 `/dev/v3pcie` 当作多个独立设备。

Soapy 使用 `driver=U230_PCIE,device=U230,addr=0`。发现结果必须经过 GET_INFO 身份/能力核验；不能只因节点存在报告 U230。现 libv3pcie 只有按 ID 打开，没有列举 API；实现前核对驱动 ID 来源，对默认 ID0 与显式 ID 进行确定性验证，不虚构全系统多卡发现。发现不得做 AD9361 初始化、改时间/参考源或发送样本；设备忙/权限不足应有可诊断结果，不将其误报成错误设备。

一个后端会话持有一个 U230ControlDevice；RX/TX、时间查询和插件共享它，所有可变配置串行化。销毁先停止并回收两方向 DMA，再销毁 no-OS/控制对象。

### 3.2 配置、能力与兼容性

- 固定物理 2R2T，逻辑物理通道 `[0]`→mask1、`[1]`→mask2、`[0,1]`→mask3。首轮拒绝重复、越界和 `[1,0]` 重排，不悄悄交换 I/Q 或物理通道身份。
- 两方向并行须同 mask/rate；运行中不允许改共享配置，包括同值 mask 写。停止后清理、提交并读回；加入相同模式的活动 peer 不重复写 mask。
- 两通道共享采样率、RX LO/TX LO 分别共享；每路增益/衰减和端口按真实能力实现。setter 成功须硬件应用/读回；未支持的热调谐在改寄存器前拒绝，不能让接收插件以为配置成功。
- 不将 U230 强塞入 Device 现有 E-series reference 枚举。引入可选能力接口用于时间/参考和带宽/端口等扩展，保留现有 Device/streamer 虚表与 E100/E200/E206/M300 行为。具体接口头与测试在实施任务中定义。
- `ENABLE_U230_PCIE=OFF` 和 Windows 不依赖 libv3pcie；调用 U230 工厂明确报未启用，不出现链接失败。
- 能力由协议/CSR/驱动 ABI 检查，BUILD_ID 用于记录身份，不代替协商。

### Task2具体接口与错误契约（已实施）

新增`include/sdr/api/DeviceCapabilities.hpp`，以`queryU230Capabilities(Device&) noexcept`做可选cross-cast；旧设备返回nullptr，不改旧Device/DataStream头或虚表。`U230DeviceCapabilities`提供：

- `initializeRf(U230Ad9361Options)`、`getRfConfiguration()`、`configureRf(U230RfConfiguration)`；后者含共享rate/两方向LO/带宽、ports、signed per-channel gain、mdB attenuation与显式tx_enabled。
- `getTimeContext()`返回snapshot/rate/configuration_generation/rate_valid；`getTimeLastPps()`、`setTimeNow(tick)`、`armTimeNextPps(tick)`、`waitTimeApplied(plan,milliseconds,cancelled)`、`cancelTimeNextPps()`。
- `getClockSources/getTimeSources/getClockSource/getTimeSource/setClockSource/setTimeSource/setSyncSource/getReferenceStatus/waitReferenceLocked`保留现U230独立枚举，不经E-series reference。

**2026-11-23 在线 RF 扩展。** 公共 `Device` 的连续 streamer 共享配置和启停锁。独立的两向 LO 在无需校准时沿用现有 DMA。带宽、共享采样率及需要校准的 LO 更新先收尾活动会话，再应用并读回 RF 参数，最后用原句柄恢复。每通道电平继续通过独立 setter 更新。RX 元数据报告重开间断，TX 播放报告以单个硬件会话为单位，`total_played_samples()` 汇总同一应用会话的已结算段。采样率更新复用初始化的 LVDS 延时并使旧时基换算失效。控制或重开失败向应用抛出异常，旧配置的自动恢复仍待实现。[在线 RF 控制实测](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/live-rf-EuELiU/README.md)

plan包含硬件application token、配置代次和主机会话request_id，防止取消后相同目标重armed的token别名。每次成功RF配置推进代次；初始化/率变化/应用故障使time-rate无效。等待timeout/cancel不取消硬件；等待不持有配置锁跨轮询。

`invalid_argument`为参数/范围/量化错误；`U230StateError`为RF应用前busy/armed/未初始化拒绝；其他runtime/传输/协议错误不能缓存成成功，应用失败使RF not-ready并尽力静音，若静音失败保留诊断。旧无符号/整数dB接口不能表达的signed gain/分数dB读回抛range_error。完整签名/使用与验证边界见[公共能力说明](../../U230_CAPABILITIES.md)。

## 4. 流生命周期与数据契约

### 4.1 状态、取消和错误

公共状态：Idle → Prepared → Armed/Running → Draining → Idle；无法证明在途 DMA 已释放的异常进入 Faulted，不允许重用未知所有权缓冲。

实施首先验证现有限会话 FPGA 控制及 ring ABI 是否能支持开放式流和有界停止。不得预设写 STOP、close 或 ioctl timeout 就能取消 DMA。若不支持，设备控制和有限流可以独立交付，但插件无限流能力保持关闭；记录缺失控制/协议和所需独立变更，不能用巨量 packet_count 或不断重新 ARM 宣称解决。

read 的数据等待超时不能隐式重启 RX。停止必须唤醒等待方、回收/核对 completion、清理 FPGA 并确认 IDLE；失败则错误可见、保持隔离。启动/停止、第二方向加入、两方向并发停止均须状态机测试。

### Task3实施检查点（2026-11-17）

[审计与反例](../../../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)：RX虽可limit=0并STOP，但预投递DMA无法取消，完整包数可能不足以完成在途请求；TX CSR无正常STOP。完整公共状态机尚未实施，不能把源DRAINED、REAP timeout、CLOSE/析构当成取消确认。Task4/5/6暂停，待独立确认底层STOP/cancel/尾包契约，不使用大计数或re-ARM绕过。

`U230DeviceCapabilities::getStreamCapabilities()`和专用控制对象同名方法只读当前CSR，发布有限路径前提及原始版本/feature；缺失bank仅接受BAD_ADDRESS，未知版本fail closed。`rx_source_stop/unbounded`独立于`dma_cancel/bounded_stop/continuous_*/generic_streamers`，后者当前均false；能力不是readiness。RF idle已补v1/v2的遗留busy/pending/error检查，未知非零stream ABI阻止RF写；测试先红后绿。

### 4.2 格式、包粒度与时间

- 固定线上 4096B 包、16B 头，单路 1020/双路每通道 510 个 sample tick；应用缓冲大小独立于这个包粒度。
- RX 拆包/解交织保留未消费部分及准确首样本 tick；既有 codec 负责 RX低I高Q/TX低Q高I 差异，不通过 memcpy 误用 RX 载荷发送。
- CS16/CF32 的 scale 在实现时由 ADC 符号扩展和 DAC 量化契约决定并测试；不能盲用其他设备的32768尺度使 RX 幅度变小，或错误放大 TX。
- TX 在会话内部可跨 write 拼包；只有真正提交的样本才计为已接受，并限定缓存容量。现硬件不支持任意长度终止语义时，非对齐 END_BURST 必须在不产生不可撤销发送前明确拒绝；不得静默补零/截尾。
- 原始 sample tick 贯穿公共层；外部秒/纳秒换算检查负值、溢出、采样率和舍入规则，不通过主机系统时钟伪造硬件时间。不以 RX 缓冲的到达时间代替源时间。
- 定时 RX/TX 必须在真实源/播放边界启动；迟到、欠载、溢出、不连续和完成区分报告，DMA 完成不等于 RF 已播放完成。

## 5. 可选时间与参考能力

复用现 `getTimeNow/getTimeLastPps/setTimeNow/armTimeNextPps/waitTimeApplied/cancelTimeNextPps` 和 reference API；公共扩展保留整数 tick、epoch、PPS count/valid、armed/applied 与故障状态。

clock source 与 time source 独立枚举：当前 Internal/GPS PPS/External PPS 按能力发布；外部10MHz未接线不发布为可用。内部 PPS 为自分频事件，不宣传为绝对参考。切换/校时只在已停止且清理完成时执行，armed 下一 PPS 校时阻止新流启动。

next-PPS 的“接收确认”和“实际应用”分开；无输入时可超时查询/取消，不阻塞普通控制至失败。采样率变化不得用新 rate 重解释旧 tick：首阶段要求停止、重新配置并明确重新设时后才能对外报告新的时间换算，更新会话配置代次使旧缓存/计划失效。

GPS PPS 的去毛刺确认有已记录延迟；不得再次平均/backdate last_pps。GPS UTC/fix、天线口时延和相位相干不在这些 API 的保证内。

## 6. 插件映射

### SoapySDR

单独注册 U230_PCIE 工厂，避免泛化 UDP/M300 发现重复/误报。setupStream 的 channels 列表转换为物理 mask；direction 两边同时配置冲突先拒绝。

实现硬件时间/last-PPS/校时、独立 source 列表与选择、只读 reference 状态。明确 next-PPS 的对应操作和未接输入返回。activateStream 的 HAS_TIME/numElems 不得忽略；支持的有限模式准确执行，未知 flags/不支持模式返回明确错误。readStream 返回对应首样本时间和溢出/不连续，writeStream/readStreamStatus 映射时间错误、欠载和实际完成事件。每项能力只有后端真实支持且验收后发布。

Gqrx 属于单独端到端验收：记录实际可执行文件、已装 Soapy/应用桥接模块、模块路径和设备参数，不假定仅编译 Soapy 插件就能直接使用。

### GNU Radio

沿用共享 device_context，不为 Source/Sink 各开独占硬件。增加物理通道列表，保留旧参数兼容；单路第二物理通道必须表达为mask2，不能仅增加“通道数=1”。首块和不连续处提供时间标签，保留内部tick避免纳秒往返误差。Sink 的定时与burst标签只映射已支持语义，不认识/不能表示时明确拒绝。停止流图必须退出worker，不残留DMA线程或持续发射。

### UHD

2026-11-24 的 [U230 UHD 候选](../../U230_UHD.md)在现有模块中独立注册 U230，通过公共能力层和原生 streamer 提供 RF 控制和即时连续收发。完整时间、定时 stream command 和 TX async event 单独跟踪，未实现的语义不伪造。

## 7. 验收与文档同步

离线 mock 覆盖：身份/能力错误、exclusive lease、mask/rate冲突、IQ转换/拆包、时间转换进位/溢出、部分缓冲、停止/异常所有权、迟到和非对齐尾包；保留现13项CTest和新增测试。执行启用/禁用U230构建和现有设备回归，插件未构建不算通过。

实板以2052201e及匹配驱动/库为基线，先只读身份/安全状态，再测试三mask的有限、开放式（若真支持）、重复启停和定时操作，PPS并行状态；每项记录真实执行时间、时长、样本数、身份和退出码。长稳/压力按原路线图单列，不用短冒烟替代。

每个任务同步更新当前状态、API/用法、计划完成项及证据。未执行记“未验收”；失败保留日志，不覆盖成通过。所有源码/文档修改未经用户明确确认不得commit/tag/merge/push。默认本会话顺序执行，不派生子代理。
