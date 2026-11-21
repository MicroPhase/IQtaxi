# U230 上位机当前状态与文档入口

更新日期为 2026-11-21。此文档区分已有专用底层 API 与待接入的 IQTAXI 公共设备/插件，不作为功能已交付的泛化声明。

## 2026-11-21 `2052203c` 应用与双工复测

- 同一版 bit 搭配 `D79C47961059634FF56A49B` 驱动和本地 IQTAXI 构建，专用双工 API 在 61.44 MS/s 通过 18 轮 STOP 矩阵、12 轮对侧持续运行时的单侧重开，以及额外 12 轮 TX 同核负载短测。
- 在真实 RX ring 上故意缺少源端排空确认。5 轮 STOP 超时均保留了原请求和映射，同代次取消后各收回 4 个终态，再成功打开新代次。恢复后的双工和 RX 单侧重开通过两轮。
- 公共 RX 路径在 4 MS/s 通过 SoapySDR 12 轮、GNU Radio 百万样本和 Gqrx 仪表控制下的 WFM 录音。安装版 `F3A3A7D43F61B058C5FE94F` 对 RX STOP 查询返回 `EINVAL`，应用运行需要匹配的内核模块与用户态库。
- 公共 TX streamer 和 Soapy TX 待接入。其后需要用两条公共流重新验证双工生命周期。发布长测、精确尾包和多板同步仍待验收。

[实板记录与产物哈希](../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md)

## 2026-11-20 U230 连续 RX 接入上位机应用

- 在归档 `20522038` 上接通 `Device` RX streamer 和独立 SoapySDR 模块 `U230_PCIE`。4 MS/s 覆盖三个物理通道组合、两种格式与两次启停，共 12 轮。实测应用缓冲区跨包仍保持时间戳连续。主动改频先停止并结算 RX，再核对 AD9361 LO 并重开。
- GNU Radio 经 `gr-osmosdr` 接收 100 万个复数样本。Gqrx 在独立配置中通过同一路径启动接收、运行中改频、WFM 解调录音并停止。使用说明见 [U230 SoapySDR](U230_SOAPYSDR.md)，日志见 [应用接入实板记录](../verification/u230/iqtaxi-integration-20261117/app-rx-20261120/README.md)。
- 发布仍有硬件验收项。真实 RX DMA 停止超时和同代次恢复已经在两份 `20522038` 镜像上验证。新布线 WNS +0.026 ns 的镜像间歇出现 TX 欠载。`ch0 H2C` 在有限 RX 与未来 TX 并发时仍可超时。公共 TX、精确尾包、发布长测、多板同步继续跟踪。[DMA 与时序证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/dma-settle-timing-20261120/README.md)

## 2026-11-20：20522038 有序 TX 故障恢复及实板复验

`20522038` 修复了有序 TX 在 DAC 边界 ABORT、DMA 结算和 FLUSH 后仍因 TX 故障锁存不能重开的路径。只有新的 link clean ACK 返回后才放行。IQTAXI 有界采集清理前首错快照；模拟 DMA 结算超时时保留映射、禁止 FLUSH 和复用。旧镜像第一次 overlap 超时的诱因未证实。

单板 AD9361 61.44 MSPS 数字回环：三种 mask、三种停止顺序共 36/36；对侧仍运行时单侧重开 24/24；原 `mask=3` 同时停止组合追加 40/40；两次实板 TX 欠载注入均留存播放快照并恢复同一会话。当前板卡为 `20522038`、公共模式可用且 DAC 零源。位流仅作调试候选：setup 余量为 0.000 ns，尚未做真实 DMA 结算超时、发布长测及多板同步。公共 streamer 和插件尚未放行。[证据与复测入口](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/tx-recovery-20522038/README.md)

## 2026-11-20：20522037 双向开放式 STOP 历史复跑失败

专用 `receiveRxUntilStopped` / `transmitTxUntilStopped` 在 `20522037` 上的第一批 18 轮数字回环通过（三种 mask、RX 先停/TX 先停/同时请求、各不复位重开一轮）。第二批 `mask=3` 同时请求用例的重开轮，在发正常 STOP 前等待有效回环前缀超时。随后设备虽可读回 GET_INFO、空闲和静音，但重新打开会话的共同 mask 配置持续返回 `BUSY`，AD9361 重初始化/PN 通过也不能恢复。故 Task 3 尚未放行，不能开放公共 streamer 或插件。[实板记录与复测入口](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/duplex-open-stop-20522037-6bX01U/README.md)。下文旧镜像记录保留供追溯。

## 当前已具备

- `include/sdr/api/U230ControlDevice.hpp` 及 `src/driver/U230/`：控制/身份、AD9361 初始化、RF 配置、有限 RX/TX 排队 DMA 会话、设备时间、PPS、参考源/DAC/驯服控制。
- 示例位于 `src/example/u230/`；已有单元测试在 `tests/u230_*_test.cpp`。
- FPGA 候选 2052201e 已完成三种配对 mask、定时数字双工、GPS PPS/驯服回归。该结论针对归档二进制/库，不表示以后源码改动仍通过。
- 目前 receiveRxStream/transmitTxStream 使用已知包数；“continuous”表示一次有限会话中相邻 DMA 不重新 ARM，不表示开放式无限流。

## 统一工厂 Task1历史验收（2026-11-17）

- `Device::makeDevice("U230", "0")` / `"U230_PCIE"` 已注册；严格地址解析、GET_INFO身份/能力核验、规范化ID级独占租约与分阶段错误诊断已实现。
- 只做身份/控制会话，不初始化RF。公共RF/时间/streamer操作明确不支持，profile数值范围暂不发布；专用API继续保留。
- ON完整构建14项CTest通过，OFF完整构建10项通过且不依赖libv3pcie；本轮未进行Windows构建。
- 板上2052201e通过两个别名×三种ID0地址、重复busy/释放验证；测试前后空闲/静音，无RF初始化、IQ DMA或bit下载。
- [用法与限制](U230_DEVICE.md)、[Task1证据](../verification/u230/iqtaxi-integration-20261117/task1/README.md)。

## 公共能力Task2（2026-11-17）

- 可选`queryU230Capabilities(Device&)`提供RF初始化/应用读回、设备时间上下文、last PPS/下一PPS token、clock/time source和reference状态；复用单一控制/phy，无旧Device/streamer虚表变更。
- RF共享rate/LO、独立gain/attenuation；停止/排空/无armed互锁；率改变需重新设时并拒绝旧代次计划。取消后相同tick重armed不会误认可撤销的旧token。
- Linux ON15/OFF10项CTest通过；原2052201e实板完成初始化PN、独立gain、共享LO、带宽、61.44↔30.72M、设时和tick斜率粗检查。未执行IQ DMA/启用RF发射、PPS长测或Windows构建。
- [公共API用法](U230_CAPABILITIES.md)、[Task2证据](../verification/u230/iqtaxi-integration-20261117/task2/README.md)。通用streamer/插件仍未交付；旧Task1证据描述的是当时状态。

## Task3当前检查点（2026-11-17，安全门未通过）

- 新增同会话只读`getStreamCapabilities()`；板上2052201e RX v2/0x3e03、TX v2/0x1f与源码审计一致。
- RX有源STOP但ring无DMA取消，STOP后可剩下无法填满的在途请求；TX无正常STOP。开放式流/有界停止/任意尾样本/通用streamer保持关闭，Task4/5/6暂停。
- 修复RF idle仅检查CSR v1而漏检当前v2的问题；补RX pending及未知ABI拒绝。有限路径mask1/2/3回压/timeout/短完成不复用和双方向fault隔离回归通过。
- 新独立构建Linux ON16/OFF11项CTest，驱动3项离线测试；实板只读能力与前后安全检查。没有运行IQ DMA/RF配置、修改RTL/bit/驱动或提交。完整异步状态机、stop唤醒/并发stop/运行中析构未实现、未验收。
- [Task3能力审计与缺口](../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)、[证据](../verification/u230/iqtaxi-integration-20261117/task3/README.md)。

## 新底层前置范围（2026-11-17，用户已确认）

用户已授权先补STOP、DMA取消/排空及终态，再补精确突发和多设备同步。同步指各设备在共同硬件tick=T选取真实RX首样本/消费TX首样本，而非同时调用主机API。现有RX已经有源端START_AT；缺的是完整协调与所有权契约，不是全部从零实现。

[细化架构设计](superpowers/specs/2026-11-17-u230-stream-stop-burst-sync-design.md)及[本轮证据](../verification/u230/iqtaxi-integration-20261117/stream-contract-design/README.md)。本轮仅文档/源码核对和9次既有仿真执行；未修改RTL/驱动/API或板卡。该设计随后已获用户确认，A1组件进度见本文末尾；原Task3安全门及Task4/5/6暂停状态未改变，真实多板同步未验收。

## 尚未交付

- 通用RX/TX streamer及流生命周期/取消/DMA所有权适配。工厂与公共RF/时间/参考控制已完成，不等于应用流已接入。
- U230 的 SoapySDR、GNU Radio 和 UHD 插件适配；Gqrx 等应用端到端可用性。
- 开放式连续流、任意长度 burst 的统一尾包语义、完整应用错误/时间元数据接口。
- 外部 10MHz 硬件、GPS UART UTC/fix、天线口时延/相位校准、规定工况满速长稳和全设计 STA/IO/CDC 签核。

不能因为插件能编译或已有 M300 分支，就报告 U230 已支持这些应用。不能循环重新 ARM 有限会话并丢弃间隙信息，来模拟无缝连续接收。

## 开发顺序及入口

1. [统一后端与插件集成设计](superpowers/specs/2026-11-17-u230-iqtaxi-integration-design.md)。
2. [分阶段实施计划](superpowers/plans/2026-11-17-u230-iqtaxi-integration.md)。
3. [真实 RF 配置与配对通道契约](U230_RF_STREAM.md)。真实 RF/空口验收仍待执行，数字回环不替代它。
4. [FPGA 当前状态、产物和证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/U230_STATUS.md)。

跨仓库链接按当前工作站布局提供；源码实现仍分别归属两仓库。原host-only阶段不改FPGA/驱动；当前已授权的底层前置按上述独立设计推进，未实施前不更改能力声明，不默认换bit或发射。新 API/行为必须在同一变更中更新设计、计划、用法、能力状态和测试证据，测试通过后也须用户明确确认才可提交。

## STOP/CANCEL A1组件进度（2026-11-17）

用户已确认[细化架构](superpowers/specs/2026-11-17-u230-stream-stop-burst-sync-design.md)。FPGA侧取消guard与Ettus终态FIFO组件已实现，完成10次新组件仿真、10次既有FPGA回归和3项driver离线回归，含6项mutation自检验证；见[本批证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/stream-stop-components-20261117/README.md)。这不是整条STOP/CANCEL通过：尚未连接真实transport、driver或host，原公共能力、Task3安全门和Task4/5/6暂停状态保持。本轮没有修改host API/功能代码，没有换bit/驱动/库或板卡操作，没有提交。下一步A2先真实transport事务结算，再接driver/host，不提前开发插件无限流。

## STOP/CANCEL A2.2 候选验证中（2026-11-17）

低层ring generation取消、生产transport排空、driver HWQ→有序PIO结算和低层host查询/取消/DAC ABORT已实现，离线回归通过，2052201f已在原XPR生成，但普通候选BAR实测失败，未进入新增取消实板测试。不是通用streamer STOP/正常TX EOB/任意N尾包，公共能力与Task4/5/6仍保持门控。完整寄存器、错误与清理顺序见[DMA取消说明](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/U230_DMA_CANCEL.md)，最终候选和板卡结果见[本批证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/stream-stop-ring-cancel-20261117/README.md)。没有自动提交或安装系统库。

A2.2普通候选板测更新：2052201f已生成，但重复下载后BAR能力均读0xffffffff，新旧driver无法绑定，尚无新增取消实板通过证据。新driver+旧2052201e控制通过；已恢复旧bit/driver并回归mask1/2/3 RX。继续BAR观测定位，完整公共STOP与插件安全门保持关闭，最终结果见本批证据README。

A2.2接续收尾：观测ILA bit已生成并保持88404个原cell位置不变，但BAR仍全ffffffff；6MHz/1MHz抓取均在上传时出现触发标记损坏，未取得有效波形，不作根因判定。最终恢复2052201e/原driver，控制和三种mask各4096包RX通过；详细证据与未完成门槛见本批README及final-results.json。新取消尚无普通bit实板验收，未提交。

## 61.44 MHz bit 20522031 实板检查（2026-11-20）

同源 `libv3pcie` 的 IQTAXI 通过 PCIe BAR/GET_INFO 和 AD9361 61.44 MSPS 初始化。mask 1 的有界定时双工在首个 RX 包上拒绝了错误的时间戳；RX-only 对照复现低 epoch 的 RX header bit 46 被置 1。早期双时钟 ILA 没有记录真实 ch1 接受。后续同一 userclk2 ILA 已确认 RX 队列出口在 ch1 真正握手前，`TDATA[110]` 就为 1；同次首包 256 个有效拍的该位置由 C2H 数据暂存、SG FIFO、PCIe TX 原样送到 IQTAXI。生产 raw dump 的该 payload 位置也恒 1（第四个 I，不是 Q），因此 PN/定时验收不能代替 SC16 位精确校验。更窄的同次 D/CE/Q 波形记录到队列发出的 Q 探针与 C2H 输入 MUX 输出分歧，后者 256/256 与主机一致，继续对照其布局和路由；不归因于 host 或已检查的 SG FIFO。软件仍按原协议严格校验，不掩盖错误。板卡已恢复至 `2052201e`。`20522031` 不作为满速、定时收发、PPS 或公共 streamer 放行证据。[FPGA/实板证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522031/README.md)。

同一 IQTAXI/驱动的物理对照：仅移位原 `20522031` 的 C2H 输入 MUX 并重布其相连网，不改协议、host、时钟树或逻辑。两次配置均通过严格 SC16 的立即/定时 RX；复测通过定时 mask 1/2/3、2R2T @ 61.44 MSPS 共 2,097,152 个 TX 包的有界逐样数字回环、GPS PPS 驯服与下一 PPS 校时。板卡恢复 `2052201e`。此结果只适用于按哈希区分的诊断镜像，不放行原图、独立源码构建或公共开放式 streamer。[验收日志](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522031/board-mux-relocate-acceptance-VQ1Y5y/run.log)

复装原 `20522031` 再次复现同一 `TDATA[110]` 错误；独立的仅 skid 输出 FF 移位也通过短立即和定时严格 RX，未改变时钟分频。另有一个与 C2H 布线无关的低层 reopen 问题：SG H2C 已排空、释放后，AXIS 适配器仍持有旧 owner，屏蔽新请求。FPGA 已接入同域按方向/通道的 SG STOP 清除该状态；真实 transport 的 1 MiB prefill/cancel/release/4 KiB 重开回归通过。[记录](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522031/README.md#独立的-sg-取消后复用故障)。尚未构建此 RTL 的候选 bit，也未放行开放式 streamer。


`20522032` 无 ILA 候选通过 `/4 → BUFG` 时钟网表核查和全局 PIPE 仿真；实板在同一驱动 (`sg_chunk_dw=1024`) 下通过 Gen2 ×4 和 BAR 矩阵，但首笔 Block DMA GET_INFO 的两个回复 beat 同一 bit104 均额外置位，主机拒绝 opcode。未执行候选 IQ、PPS 或 cancel/reopen，已恢复 `2052201e` 并验证空闲静音。公共持续流能力保持关闭。[候选证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522032/README.md)


`20522032` 的单 LUT 诊断对照（非原候选 bit）恢复了四笔 Block 控制数据和 IQTAXI GET_INFO 3/3，AD9361 初始化与立即 RX 的 PN/SC16 样本通过；定时 RX 首 tick 仍被上位机拒绝（`0x000000003c66192b` → `0x200000003c66192b`，只差 bit61）。立即 RX 的 32 个包头也有该异常，因此不能用 PN/样本通过代替绝对时间戳门禁。已恢复 `2052201e`，这次未放行双工、GPS/PPS、取消或公共开放式流。[板测](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522032/board-final-mwr-mux-DgTNhF/run.log) · [阶段证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522032/README.md)。

同一 `20522032` 派生的双域 ILA 诊断对照通过逐位控制和 AD9361 初始化。mask1 的高 epoch 定时 RX 32 包、绝对首 tick 和严格 SC16 通过；低 epoch 再次被拒绝（`0x0000000058eb6dc6` → `0x2000000058eb6dc6`）。PCIe 域触发快照中的包头寄存器和 skid 输入与上位机异常一致，但波形出现奇数行成片全零，radio 写侧未 FULL，暂不认定首次故障点。板卡已恢复 `2052201e` 并验证空闲静音；没有放宽 IQTAXI 的时间校验，也没有放行持续双工。 [FPGA 证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522032/README.md)

无 ILA 物理 A/B：两份 `20522032` 单 LUT 派生镜像均通过控制和高 epoch 严格定时 RX。仅对换 FPGA 同一 slice 内的 BFF/CFF，低 epoch 首包的坏位随 CFF 从 bit61 换到 bit59；逻辑、参考/采样时钟、IQTAXI、驱动全部不变。保持严格拒收，不在上位机屏蔽高位。两次均恢复 `2052201e`。这将该例缩小到 FPGA 的物理位置及邻近路径，不是正常构建、持续全双工或同步能力验收。[物理 A/B 与日志](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522032/README.md#无-ila-的成对寄存器换位错误从-bit61-迁移到-bit59)


`20522032` 同一 opt 网表重新普通布局布线的候选（bit SHA-256 `d1cbda256a8cfd5b…`）：`BUFR ÷4 → BUFG` 已路由，STA +0.026/+0.029 ns，19 项时钟/定时仿真通过。但实板通过只读 BAR 后在首笔 Block `GET_INFO` 仍复现 lane104 的 0→1，严格探针拒收。未执行候选 IQ、GPS/PPS、取消或开放式流测试，板卡已恢复 `2052201e` 并确认空闲静音。换实现策略虽改变其他位置，未改变该 MWr 写选择 LUT 的位置及输出局部路由；此结果不能证明正常构建已稳定。[候选与物理对照](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/radio-clock-20522032/README.md)


RX 包对齐正常停止已完成 FPGA 源端仿真，生产入口仍未接入 CSR/DMA 停止结算，未变更公开能力。旧 STOP 仍可丢弃未提交的尾包；本次未生成/下载新 bit。[源端证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/rx-packet-boundary-stop-piuggq/README.md)

`20522033` 保留 `BUFR ÷4 → BUFG`，仿真、全局 PIPE 和最终静态时序通过，已导出无 ILA 候选 bit，未上板。增加的 FPGA 包对齐 RX STOP（ABI v2 RX feature `0x4000`）只证明源端停止和应用 AXIS 最后一包排空；不表示 DMA 已结算，也不开放 IQTAXI 持续流 API。[时钟、STOP 与候选产物](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/rx-stop-axis-fence-07yTpt/README.md)

`20522034` 的 SG 门铃不再把取消代次比较扇入 Ettus FIFO 写使能，未改接口、时钟/XDC 或驱动。默认路由另有 125 MHz reset → engine CE 违例，自动 post-route 优化后 WNS/WHS +0.007/+0.037 ns；已导出并在 Bus Master 关闭、无驱动下通过 Gen2 ×4 BAR 和两轮 8 个空 ring 检查。候选未执行 DMA GET_INFO / IQ / GPS PPS；已恢复 `2052201e` 并验证空闲静音。开放式流未验收。[证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/userclk2-doorbell-isolation-oaWWnp/README.md)

`20522035` 将 DMA engine 元数据锁存在授予阶段。真实 transport、SG 队列、全局 PIPE 和 radio 定时/复位模型已通过，旧网表的 READY/reset 到 metadata CE/D 路径已消除。首轮还剩 125 MHz reset → H2C pending 路径，后优化 STA 裕量约零；导出前 live XPR 变化，首轮未生成 bit。当前另用冻结工程/IP 输入复跑，不代表实板或稳定重复构建通过。新增真实 SG 停机试验确认 8 KiB 请求中前 4 KiB 已写入但仍无正常完成，旧 CANCEL 返回 actual=0，不能保护最后一帧的交付语义。[证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/userclk2-engine-metadata-lcOesv/README.md)

## 2026-11-20：当前板上 GUI 20522027 的 IQTAXI 预检

当前 IQTAXI 源码全新构建，显式使用该构建的库，16/16 CTest 通过。当前板卡保持用户下载的 GUI bit 与原 1024-DW 驱动；通过实际 libv3pcie 对 FPGA ID 0 做 640 次 BAR 只读检查，strace 确认包括打开时能力检查共 641 个只读 ioctl，无新增 AER。端点仍无 IOMMU group，实板脚本在 DMA 前拒绝执行：尚未读运行时 BUILD_ID、初始化 AD9361 或跑 IQ。已保存同一 bit、库哈希与分阶段命令。[预检证据与复测入口](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/gui-20522027-iqtaxi-preflight-yiuv5S/README.md)。

同日随后在确认板卡空闲和同一驱动后实测：`20522027` 单笔 32 字节 Block GET_INFO、AD9361 61.44 MSPS PN、mask=3 定时数字双工 256/16384/262144/2097152 包均通过。最长实际 TX 样本时段 17.408 s，每通道核对 1,069,547,520 个样本，回环偏移固定 13 tick；RX/TX ring 无错误、AER 无增量。板卡保留原 bit，已核验空闲及静音。本结论仅限归档 bit 和有限会话，不表示开放式流、GPS PPS 或重复构建已验收。[实板证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/gui-20522027-iqtaxi-preflight-yiuv5S/board-single-get-info-mrBvbe/RESULTS.md)。

`20522035` 冻结复跑已通过布线/CDC 门并生成无 ILA bit，WNS/WHS 为 +0.000/+0.042 ns；[bit/DCP 校验清单](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/userclk2-engine-metadata-lcOesv/frozen-rebuild-20522035-Lpb4eQ/artifacts.sha256)。独立从综合开始重跑中，搬移并校验了相同的 699 项输入，[同输入复跑](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/userclk2-engine-metadata-lcOesv/repeat-identical-20522035-WwgYAH/run.log)。候选都未上板，不和 `20522027` 的实板结果合并。

正常 RX STOP 已将 MWr 尾 TLP 封存组件合入当前源码。无 EOS 的旧版失败；集成后 32 个组件用例及旧路径/真实账本通过。生产调用暂不使能，仍缺 SG 有序 EOS、实际长度和终态/驱动联合放行。[计划和证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/superpowers/plans/2026-11-20-u230-rx-mwr-tail-seal.md)。

## 2026-11-20 接续：RX STOP 真实 transport 前置验证

FPGA 侧将可选 EOS 接入生产 PCIe transport/router，18 个真实 MRd/CplD/MWr 请求通过，覆盖独立读写排空、已分配未发送读、两笔未完成读、EOS 后 ABORT 与 5 拍快速重开；读写排空负对照均能检出提前完成。现有 18 项 SG 组件、默认四通道双向及 CANCEL 回归通过。当前上位机构建与 16/16 CTest 再次通过；配套基线最小 GET_INFO 返回 `20522027`，驱动身份匹配，AER 无新增。[本轮证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/rx-stop-transport-20261120/README.md)。

本轮未修改 IQTAXI 功能或 DMA ABI；request wrapper/ring 尚未使能 EOS。仍需接 RX 包栅栏/停止 generation、实际长度终态、驱动有序结算与最后有效段发布，开放式流和公共 streamer 能力仍关闭。没有生成/下载新 bit，没有提交。
