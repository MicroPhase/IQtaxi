# U230 IQTAXI 上位机集成实施计划

> 执行方式：`superpowers:executing-plans`，当前会话顺序推进，不自动派生子代理。每任务按复现 → 最小修复 → 回归 → 同步文档和证据执行；提交必须另获用户明确确认。以下验收矩阵区分已通过范围与尚未满足的原始条目。

**Goal:** 将已有 U230 专用控制/有限收发接入 IQTAXI 公共设备和真实可支持的流/时间能力，继而接入 SoapySDR/GNU Radio。

**Architecture:** 独立 U230 后端持有一个现有 U230ControlDevice，公共可选能力扩展不改旧设备虚表，插件使用该共享会话。先证明生命周期/取消/尾包边界，再发布流能力。

**Tech Stack:** Linux C++17、CMake/CTest、libv3pcie、SoapySDR、GNU Radio；不修改 RTL 或内核 ABI。

**Spec:** [集成设计](../specs/2026-11-17-u230-iqtaxi-integration-design.md)。

> **后继前置（2026-11-17）：** FPGA/驱动停止与 DMA 取消、精确突发和多设备共同 T 启动由已确认的[跨层设计](../specs/2026-11-17-u230-stream-stop-burst-sync-design.md)单独跟踪；本计划的 host-only 约束不适用于该跨层工作。

## 2026-11-23 验收矩阵

开发检查点为板上 `2052203c`、FPGA/PCIe 工作树 `6b94754`、`ant_pcie` 基线 `c3b65b7`、内核模块 `D79C47961059634FF56A49B`（`sg_chunk_dw=1024`）及 IQTAXI `4dd907a`。原 Vivado 工程和 `constrs_1` 仍是后续硬件构建入口。现有 RX FIFO 锁外拷贝和 2R CF32 SSE2 改动属于独立构建的工作树候选。[源码与构建归档](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/README.md) · [RX 候选实测](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/rx-service-F1n83p/README.md)

| 任务 | 已验收范围 | 未收口范围 |
| --- | --- | --- |
| 1：工厂 | [Linux ON/OFF、实板身份、租约](../../../verification/u230/iqtaxi-integration-20261117/task1/README.md) | Windows 未构建。 |
| 2：公共控制 | [Linux 公共 RF、时间、PPS/参考](../../../verification/u230/iqtaxi-integration-20261117/task2/README.md) · [在线 RF 控制实测](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/live-rf-EuELiU/README.md) | 11 月 24 日完成同一延时下的 [七档 2R2T LVDS PN](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/lvds-rate-pn-Avje98/README.md)。全频段调谐仍待验证。 |
| 3：生命周期 | [`2052203c` 专用 STOP 18 轮、单侧重开 12 轮、真实 RX 超时和同代次恢复 5 轮](../../../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md) | [软件注入的 TX 超时和结算终态回归](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/tx-software-settlement-IqlbdQ/README.md)已通过。真实 H2C 延迟后的结算与恢复仍待验收。 |
| 4：公共 streamer | [包对齐公共 RX/TX、共用租约、三 mask × 三 STOP 顺序、满速约 10 s](../../../verification/u230/iqtaxi-integration-20261117/app-tx-2052203c-20261121/README.md) | 精确任意样本尾部、公共层完整定时语义。 |
| 5：SoapySDR | [4 MS/s 双工、格式和通道组合、重复启停](../../../verification/u230/iqtaxi-integration-20261117/app-tx-2052203c-20261121/README.md) · [Gqrx 4 MS/s 接收、调谐与 WFM 录音](../../../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md) | Soapy RX 在线 LO/带宽/采样率已复测。11 月 24 日通过 [2T 残包保护、补齐后改速、硬件播放计数和在线增益双工](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/uhd-timed-rx-JvyICL/README.md#soapy-在线控制回归)。Soapy 满速、定时激活、突发标志和候选版安装回归待验证。 |
| 6：GNU Radio | 原生 IQTAXI 双工、简洁 1R1T/2R2T、每通道在线增益/衰减和 FFT 切换已有证据。RX 候选完成一轮完整流图 60 s 固定压力双工，RX 零间断，TX 接收与播放一致（TX Muted）。11 月 24 日新增[原生 RX 间断标签](../../U230_GNURADIO.md#rx-间断标签)并通过三种 mask 的在线采样率切换验证。[原生块](../../../verification/u230/iqtaxi-integration-20261117/grc-native-2052203c-20261123/README.md) · [简洁 2R2T](../../../verification/u230/iqtaxi-integration-20261117/grc-simple-2052203c-20261123/README.md) · [压力复测](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/rx-service-F1n83p/README.md) | 标准 `rx_time` 已通过三种 mask 的启动、改速和 STOP 重开。2R @ 4 MS/s 的实际应用 FIFO 溢出已验证恢复标签。定时和突发待测。GNU Radio 的满速稳定性作为应用测试跟踪。 |
| 7：开发基线与发布 | 用户已确认 IQTAXI 直连连续收发达到当前开发基线，允许个别丢包丢样。RX 候选的 IQTAXI 直连 CS16、CF32 各约 60 秒通过，CF32 在 MSI CPU 12 工况通过 600 秒压力双工。[实测报告](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/native-soak-diagnosis-n5fypB/README.md) | MSI CPU 2 同核压力复测约 249 秒通过，历史失败仍需定位。发布验收暂缓。 |
| UHD 应用接入 | 系统版 UHD 发现与探测、mask 1/2/3 的连续静音双工、Gqrx 单通道频谱与 IQ 录制。[使用及实测](../../U230_UHD.md) | UHD RX 样本时间戳已通过分片、改速和 STOP 重开。候选版 GNU Radio USRP Source 双通道预约起流通过。PPS、定时 TX 和突发语义待实现。其他 UHD 应用需分别验证。 |

## 下一轮执行顺序

新版工具在送数期间检查 RX 退出和进展，先发 TX STOP，分别记录 RX/TX 终态。CF32 压力已在 MSI CPU 12 工况通过 600 秒。继续核对 CPU 2 同核压力下 RX 补请求、C2H 出队和 FPGA 首故障的相对时刻。[实测报告](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/native-soak-diagnosis-n5fypB/README.md)

1. **补真实 TX DMA 结算超时与恢复。** 在已接受的 TX DMA 请求延迟结算时，验证旧会话缓冲与代次保留到终态，再重开 TX 并核对 RX。现有 33 轮实板取消在预算内结算，延迟 2 ms 的超时语义已有 XSim 证据。[取消与超时记录](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/board-settlement-8lSc3x/README.md)
2. **复测真实内存压力下的 TX ring 分配。** [四个内核分配故障点](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/tx-software-settlement-IqlbdQ/README.md#内核-tx-ring-部分分配失败)的资源释放和同句柄重开已通过。继续评估 order-8 碎片化对 16 × 1 MiB 配置的影响。
3. **扩大在线 RF 控制验收。** 复测跨增益表、触发 TX 正交校准的 LO 更新及调参失败后的恢复。已完成 [七档 `2R2T` 的 RX/TX PN](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/lvds-rate-pn-Avje98/README.md)。[在线 RF 控制实测](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/live-rf-EuELiU/README.md)
4. **推进精确突发。** 精确 N 样本、任意尾包、公共定时语义与插件映射按跨层设计推进。[跨层设计](../specs/2026-11-17-u230-stream-stop-burst-sync-design.md)

在线 RF 候选之前的单板复核覆盖 TX 取消结算、TX ring 部分用户映射失败后的同 fd 重开、旧版在线参数拒绝、停流后调谐及四档采样率切换。真实 TX 超时、内核 ring 分配失败及精确突发仍开放。[实测、命令参数和测试源码](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/remaining-acceptance-CnDe6G/README.md)

## 本阶段暂缓验收

- 多板同步，包括双板共同 PPS、共同未来 tick、首样本偏差及失锁行为，以及外部 10 MHz 和 RF 相干。[跨层设计](../specs/2026-11-17-u230-stream-stop-burst-sync-design.md)
- 发布验收，包括固定交付组合、60 分钟长测与并发控制、冷启动、重枚举、回滚、实际 RF 和时序签核。[FPGA 路线图](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/superpowers/plans/2026-11-07-u230-sdr-roadmap.md)

## 全局约束

- 当前仓库 `/home/wcc/mp_demo/custom_api/MICROPHASE_IQ_TAXI`；FPGA状态入口 `/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/U230_STATUS.md`。
- 物理2R2T，channels `[0]`/`[1]`/`[0,1]` 对应mask1/2/3，双工同mask/rate；运行中不切换。
- 不改FPGA/驱动/IQ协议，不替换已测bit；若确需改硬件先列证据和独立方案。
- 整数sample tick为内部基准；不能忽略定时flags、默补TX尾包或通过重启有限会话伪造连续。
- 保持 E100/E200/E206/M300 和 ENABLE_U230_PCIE=OFF/Windows 兼容；默认不发射。
- 每步归档在 `verification/u230/iqtaxi-integration-20261117/` 的任务子目录，记录两仓库HEAD+未提交输入哈希、命令/退出码/日志及bit/驱动/库身份。
- 所有commit/tag/merge/push等待用户明确授权；下列任务仅归档，不自动提交。

## Task 1：设备身份、地址与工厂（独立可验收）

**文件：** 新增 `src/driver/U230/u230_device_impl.hpp/.cpp`、`u230_discovery.hpp/.cpp`、`tests/u230_device_factory_test.cpp`；修改 `src/driver/device.cpp`、`include/sdr/api/DeviceProfile.hpp`、`src/driver/CMakeLists.txt`。

**接口约定：** `Device::makeDevice("U230", "0")` / `"U230_PCIE"` 创建U230；空地址归一为ID0，带符号/尾字符/溢出拒绝。discover只做控制身份/能力探测，不初始化RF。设备初始化状态必须真实，不返回含空控制对象的“成功”实例。

- [x] 写地址/别名/profile/身份错误/关闭功能构建的红测试；mock证明UDP/M300不会进入U230分支。
- [x] 运行新增测试并记录预期失败；读现驱动ID分配规则，确定ID0/显式ID探测路径，不虚构列举API。
- [x] 最小实现独立后端和单对象租约；尚未实现的stream接口明确抛不支持，不返回假成功。
- [x] 运行新增factory测试、既有CTest；构建U230 OFF配置，检查无v3pcie依赖/符号。
- [x] 更新状态入口及示例打开参数；记录本任务实际支持范围。

**完成证据（2026-11-17）：** [Task1归档](../../../verification/u230/iqtaxi-integration-20261117/task1/README.md)。启用14项、禁用10项CTest及只读实板工厂检查通过，新增实现严格编译检查通过；未执行Windows构建。额外修改U230ControlDevice访问异常类型，以避免DMA错误被误报为发现失败。Task1验收时Task2/3/4/5/6/7未完成，不发布公共RF/时间/流或插件支持；当前进度见下列任务。

## Task 2：公共时间/参考能力与RF配置（独立可验收）

**文件：** 新增 `include/sdr/api/DeviceCapabilities.hpp`、`src/driver/U230/u230_device_capabilities.hpp/.cpp`、`tests/u230_device_capabilities_test.cpp`；按需修改 `src/driver/U230/u230_ad9361_controller.hpp/.cpp`、`include/sdr/api/U230ControlDevice.hpp`、`src/driver/U230/u230_control_device.cpp`，以及Task1后端和CMake。

**接口约定：** 可选能力从Device对象查询，不修改旧Device/streamer的虚表。支持时间tick/last PPS/next PPS token及source/status，继续用现U230Time/U230Reference数据结构；各旧设备无该接口时明确不支持，不进行E-series reference误路由。RF setter须读回应用，配置代次跟随rate改变。

- [x] 写mock红测试：高低字原子时间、无PPS、armed互锁、超时取消、率变更使旧时间计划失效、共享LO/rate、per-channel增益及衰减边界。
- [x] 明确扩展头签名后再实现；把该接口定义和错误契约同步到设计/测试，不让插件先绑定未确定接口。
- [x] 最小实现使用单个no-OS上下文和同一控制会话；运行中调谐若未支持则先拒绝，硬件应用失败不得只改缓存。
- [x] 运行新增测试及现time/reference/no-OS回归；校验当前硬件能力不发布外部10MHz。
- [x] 更新公共API说明、来源切换/设时使用示例和状态入口。

**完成证据（2026-11-17）：** [Task2归档](../../../verification/u230/iqtaxi-integration-20261117/task2/README.md)。Linux ON15/OFF10项CTest，原2052201e上RF控制/时间上下文限定实板测试通过。增加host request_id区分取消后相同目标重armed；旧Device/DataStream头不变。普通setter复用同一phy；rate变化做数字retune。未做Windows构建、插件、IQ/空口或新一轮GPS驯服长测，未改FPGA/驱动/系统安装，未提交。

## Task 3：流状态、取消与硬件表达能力检查点

**原计划文件（完整session暂缓）：** `src/driver/U230/u230_stream_session.hpp/.cpp`。**本轮实际文件：** 新增 `include/sdr/api/U230StreamCapabilities.hpp`、`src/driver/U230/u230_stream_capabilities.hpp`、`tests/u230_stream_lifecycle_test.cpp`；核对/按需修改现 `u230_rx_dma_pump.hpp`、`u230_tx_dma_pump.hpp`、`u230_control_device.cpp`、`U230RxStream.hpp`、`U230TxStream.hpp`；不修改驱动/RTL。

**接口约定：** Task1后端共享会话；Idle/Prepared/Armed/Running/Draining/Faulted转移明确，停止请求有界且不复用在途缓冲。现有限API保持兼容。read等待超时与DMA取消区分。

- [x] 完成 RX/TX CSR 与 ring ABI 的能力审计，并记录旧基线的停止、取消、排空与尾包边界。[能力审计](../../../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)
- [x] `2052203c` 实板通过包对齐开放式双工的三种 STOP 顺序、对侧运行时的单侧重开，以及五轮 RX DMA 结算超时和同代次恢复。[实板记录](../../../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md)
- [ ] 补真实 TX DMA 结算超时和恢复。Task 7 跟踪同代次结算、逐笔终态、映射所有权和 RX 连续性。
- [ ] 在最终候选上复测反压、并发 STOP、阻塞调用唤醒、运行中关闭及对侧会话隔离。配对 mask 和 rate 冲突应有明确错误。

**Task3检查点（2026-11-17）：** [能力审计](../../../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)与[证据](../../../verification/u230/iqtaxi-integration-20261117/task3/README.md)。RX有源STOP/limit=0，但ring无取消且STOP可能留下不足长度的预投递请求；TX无正常STOP。有界停止、开放式流、任意尾样本及公共streamer保持false；Task4/5/6暂停，不能将本任务整体标成通过。实际交付同会话只读`getStreamCapabilities`，有限pump回压/timeout/错误所有权回归、跨方向fault隔离；修复RF idle检查漏掉CSR v2及RX pending。Linux ON16/OFF11项CTest及驱动3项离线测试、板上2052201e只读能力/安全检查归档。首项中的匹配加入/冲突、反压、有限DMA超时已覆盖；stop唤醒/并发stop/运行中析构等公共生命周期仍不支持，故该项与完整lifecycle验收仍未勾选。没有创建占位session、修改RTL/ABI/bit或提交。

## Task 4：通用streamer、拆包/拼包与时间（依赖Task3通过）

**文件：** 新增 `src/driver/U230/u230_rx_streamer.hpp/.cpp`、`u230_tx_streamer.hpp/.cpp`、`u230_stream_codec.hpp`、`tests/u230_streamer_test.cpp`；修改Task1后端/CMake，复用现 `u230_iq_protocol.hpp`。

**接口约定：** 适配现rx_streamer/tx_streamer，原生tick贯穿；物理通道列表固定映射mask；分包输出首样本tick=包tick+已消费采样时刻数。应用buffer无需等于1020/510样本；未支持的非对齐burst明确拒绝。

- [x] 公共 RX/TX 支持 CS16/CF32、物理 mask 1/2/3、共享设备会话和包对齐 STOP。实板已通过三种 mask × 三种 STOP 顺序。[公共收发记录](../../../verification/u230/iqtaxi-integration-20261117/app-tx-2052203c-20261121/README.md)
- [x] RX 可跨包返回部分读取并保留首 tick。TX 接受完整 IQ 包，正常 STOP 核对实际播放样本、首末 tick 和包计数。[Device 接口](../../U230_DEVICE.md)
- [x] 公共 RX streamer 支持按 FPGA tick 预约连续起流。UHD 和 GNU Radio 的 stock UHD Source 已验证双通道共用首 tick、预约取消及重开。
- [ ] 补公共 TX 定时启动和精确 N 样本，包括 RX 第 N 样本封包、TX 第 N 样本结束播放及尾包有效字节与总线对齐的区分。覆盖三种 mask、包内边界、跨包边界及超时恢复。[跨层设计](../specs/2026-11-17-u230-stream-stop-burst-sync-design.md)
- [ ] 在同一候选上对齐原生 API、Soapy 和 GNU Radio 的时间戳、错误及不支持模式的反馈。

## Task 5：SoapySDR适配（依赖Task1/2及可用的Task4能力）

**文件：** 修改 `src/soapysdr/IQTAXI/Registration.cpp`、`iqtaxiDevice.hpp`、`iqtaxi_Settings.cpp`、`iqtaxi_Streaming.cpp`、`CMakeLists.txt`；新增 `tests/u230_soapy_contract_test.cpp` 和 `docs/U230_SOAPYSDR.md`。

**接口约定：** `driver=U230_PCIE,device=U230,addr=0`；不改既有UDP/M300发现语义。hardware time/last PPS/next PPS、source和reference状态通过Task2能力映射；flags/timeNs/numElems严格验证。返回实际支持的格式/通道/速率，不猜范围。

- [x] U230 Soapy 枚举、控制、双工、格式/物理通道组合、重复启停有实测记录。Gqrx 已做实际接收、调谐和 WFM 录音。[Soapy 使用与限制](../../U230_SOAPYSDR.md) · [应用实测](../../../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md)
- [ ] 固定安装版插件路径、SDK 与 IQTAXI 库，重新验证 Soapy 枚举/probe、4 MS/s 双工和 Gqrx 接收。
- [ ] 待公共定时和精确突发能力具备后，联测 `HAS_TIME`、`END_BURST`、实际首末样本与 RX/TX 状态。

## Task 6：GNU Radio适配（依赖公共后端能力，不复制底层）

**当前入口。** `src/gnuradio/lib/u230_blocks.cpp`、`src/gnuradio/python/iqtaxi/u230_demo.py`、`src/gnuradio/u230_gui_1r1t.grc`、`src/gnuradio/u230_gui_2r2t_simple.grc` 和 `tests/u230_grc_duplex_hw.py`。

**接口约定：** Source/Sink共用Task1会话，保留旧产品/参数兼容；用物理channel列表区分CH0/CH1单路。rx_time/对应元数据与真实首tick一致，sink不忽略不支持的定时/burst标签。

- [x] 原生 C++ RX/TX 直接接公共 IQTAXI 会话，简洁示例包含 1R1T/2R2T、基带信号、频谱、时域和可调 FFT。在线 RX 增益和 TX 衰减独立按物理通道应用并读回。[GNU Radio 使用与限制](../../U230_GNURADIO.md)
- [x] 简洁 2R2T 在同一流图上自动应用两向 LO、两向带宽和共享采样率。7.68 → 15.36 MS/s 实测按读回值更新应用参数，RX 报告间断，TX 累计播放与提交相符。[在线 RF 控制实测](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/live-rf-EuELiU/README.md)
- [x] 在单板初始化后复用 LVDS 延时，核对 [七档 `2R2T` RX/TX PN](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/lvds-rate-pn-Avje98/README.md)。
- [ ] 扩展在线改速覆盖，量化时间基准变化和 RF 稳定时间。
- [ ] 应用回归（非 U230 基线门槛）：满速压力下重复完整显示及简洁 2R2T，覆盖 `4096 → 32768 → 4096`、两路显示均刷新、在线控制、正常 STOP 后计数守恒。使用 Git 保存的静音样例运行示例回归。
- [x] 原生 RX Source 在恢复后的第一个有效样本添加 `iqtaxi_rx_gap`，标签附带该样本的原始 tick。mask 1、2、3 在线改采样率均已实板验证。双通道标签位置和 tick 一致。
- [x] 原生 GNU Radio `rx_time` 和 UHD `has_time_spec` 使用 IQTAXI 的会话首样本元数据。mask 1、2、3 实测首段、在线改速后停发时间戳和 STOP 重开后恢复。UHD 单包分片按包内偏移换算。
- [x] 通过阻塞 GNU Radio 下游令 2R @ 4 MS/s 的应用 FIFO 实际溢出。两路恢复标签位于同一样本，`rx_time` 换算回 tick 与 `iqtaxi_rx_gap` 相等。
- [ ] 定时 TX 与突发标签依赖 Task 4。

**2026-11-20 应用接入进度**

当时验证了公共 RX 和经 `gr-osmosdr` 的 Soapy 接收，是历史结果。公共 TX 和 IQTAXI 原生块的后继实测见页首矩阵。[当时的应用实测](../../../verification/u230/iqtaxi-integration-20261117/app-rx-20261120/README.md)

## Task 7：统一实板验收与文档归档

**文件：** 新增 `src/example/u230/u230_device_stream.cpp`、`verification/u230/iqtaxi-integration-20261117/README.md` 及结果；修改 `src/example/CMakeLists.txt`、两仓库状态索引和本计划。

- [ ] 只读preflight记录实际设备、bit/驱动/库身份及安全状态；默认不换bit/驱动、不外部RF发射。
- [ ] 按mask1/2/3测试有限收发、定时首tick、实际已支持的连续流、重复启停、停止超时及PPS状态；记录真实样本数/时长，不满足模式直接报告不支持。
- [ ] 以 IQTAXI 公共 RX/TX 直连作为连续流验收入口。用户已接受当前开发基线的个别丢包丢样。GNU Radio、Soapy/Gqrx 按应用兼容性跟踪。UHD 首轮连续流结果见 [专项计划](2026-11-24-u230-uhd.md)；UHD 应用级兼容、srsRAN/OAI 属于后续范围。
- [ ] 新旧测试回归并核对U230 OFF构建；归档日志、命令、退出码、未提交输入哈希和所有失败。
- [ ] 同步本计划、设计、用户文档与两仓库状态；停止RX/TX、静音并核对最终安全状态。等待用户确认，不提交。

### 单板异常诊断与恢复

- [ ] **固定运行身份。** 在新一轮复测前记录运行时 BUILD_ID、bit/DCP 哈希、模块 `srcversion`/哈希、实际加载的 `libv3pcie`、IQTAXI 和插件路径/哈希、工作树输入、内核、采样率、mask、TX Muted 与板卡初始状态。工程保存的 generic 不算板上读回。
- [ ] **RX 直连连续性。** 按每次读出的首 tick 与上一批末 tick 核对样本顺序和间断标志；记录运行期丢包、丢样和间断，并核对流是否持续运行。若直连也复现应用 FIFO 溢出，同时记录 REAP、FIFO 水位和消费线程耗时，区分运行期丢包与 STOP 后取消。GNU Radio 压力结果单列，不以该入口的通过或失败判定直连。[历史应用 RX 时间线](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/rx-service-F1n83p/rx-timeline.txt)
- [ ] **TX 播放器欠载。** 两次 DMA 对账定位到 256 包批次的最后一包最后一个样本，相关请求最终全长完成。将当次应用提交、H2C 进度、后继包 commit 和 DAC valid 与首故障 tick 对齐。回归覆盖批次尾部和历史预约起播的第 33 包边界。正常结束核对应用接受数与 FPGA 播放数。[TX 对账](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/rx-service-F1n83p/tx-fault-batches.txt)
- [x] **TX ring 部分分配失败回滚。** 16 × 1 MiB 配置在四个分配点注入 `ENOMEM`，均释放已分配的 DMA 内存，并在同一文件句柄重开。[诊断回归](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/tx-software-settlement-IqlbdQ/README.md#内核-tx-ring-部分分配失败)
- [ ] **TX ring 内存压力。** 在 16 × 1 MiB 配置下已定位到内核 `dma_alloc_attrs` 的 order-8 连续页分配失败。评估可重复分配方案并在真实压力下反复打开。验收同时验证请求深度和 TX 供数余量。[内核记录](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/rx-service-F1n83p/kernel-retry.log)
- [x] **软件超时和终态校验。** 用户态 SDK 超时注入后使用真实 ioctl 结算原代次，同一 TX streamer 重开且 RX tick 连续。离线回归覆盖错误终态时保留 DMA 映射。[双工与离线回归](/home/wcc/wcc_demo/pcie_checkpoints/u230-2052203c-iqtaxi-20261123/tx-software-settlement-IqlbdQ/README.md#tx-停止超时)
- [ ] **实测 TX DMA 结算超时和恢复。** 在 TX 静音、有真实在途描述符，并能受控推迟结算的条件下触发超时；记录 generation、映射、终态和清理前播放快照。超时后不得提前 FLUSH、释放或复用未结算缓冲；证明每笔请求只产生一个终态，确认结算后新代次才能重开，并验证运行中 RX 不出现间断。1 MiB 请求的 33 轮和 4 MiB 请求的 12 轮均在 1 ms 预算内完成。实板超时验证仍需受控推迟 H2C Completion，应用断供与软件故障注入只能覆盖各自路径。
### 发布验证记录（暂缓）

- [ ] **同一候选用原生 IQTAXI 跑满速阶梯和恢复矩阵。** 先跑 1 分钟功能压力、再 10 分钟满速；最终在空闲和固定 CPU/内存压力下各跑一轮 60 分钟，两轮均加入本地状态与定期 SPI/AXI 控制。记录每通道有效吞吐及运行中的丢失、重复、错序、时间间断、溢出、欠载与恢复。当前开发基线允许个别丢包丢样，发布量化容限待确定。核对冷启动、重枚举、回滚及系统安装后实际加载的驱动和 IQTAXI 库。保存每轮命令、退出码、失败和最终空闲/静音读回。RF 和时序签核分别归档。完整门槛见 [P4 路线图](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/superpowers/plans/2026-11-07-u230-sdr-roadmap.md)。

## 执行命令基线与完成规则

以下命令在仓库根执行；新的构建目录不替换系统安装或当前已测库。测试二进制/CTest名称按本计划新增后固定，当前不存在不算通过。

```bash
cmake -S . -B build/u230-integration -DENABLE_U230_PCIE=ON \
  -DENABLE_SOAPYSDR_IQTAXI=ON -DENABLE_GNURADIO_IQTAXI=ON
cmake --build build/u230-integration -j4
ctest --test-dir build/u230-integration --output-on-failure
cmake -S . -B build/u230-disabled -DENABLE_U230_PCIE=OFF \
  -DENABLE_SOAPYSDR_IQTAXI=OFF -DENABLE_GNURADIO_IQTAXI=OFF
cmake --build build/u230-disabled -j4
ctest --test-dir build/u230-disabled --output-on-failure
```

每个新增测试首次必须观察预期失败，再观察实现后的通过；CTest注册不能让0测试冒充成功。Task 3 按页首已验收的包对齐范围为 Task 4–6 提供能力。精确尾包和公共定时以跨层验收结果为准。P4 的 60 分钟满速与压力轮次留待发布验收阶段，届时按同一发布候选归档。
