# U230 流停止、DMA所有权、精确突发与多设备定时收发设计

设计日期：2026-11-17。用户已确认停止与所有权契约，并明确“同步采集”是多个设备在同一硬件 timestamp 开始 RX/TX。

**2026-11-23 验收边界：** `2052203c` 已验证包对齐 STOP、单侧重开、真实 RX DMA 结算超时和同代次恢复，以及公共 RX/TX 和插件的限定连续模式。正常 TX 排空已对照 FPGA 播放计数；应用断供未覆盖真实 TX DMA 结算超时。精确任意 N 样本、非整包尾部及真实多设备同步仍未交付。见[集成验收矩阵](../plans/2026-11-17-u230-iqtaxi-integration.md)。

本文是[IQTAXI集成设计](2026-11-17-u230-iqtaxi-integration-design.md)的跨层前置设计，后续章节保留设计契约和阶段历史；其中旧 Task 4–6 暂停、公共 streamer 关闭的结论只适用于当时产物。

## 1. 目标、范围与不变项

先解决停止与DMA所有权，再支持按样本计数的突发及多设备共同未来时刻启动，最后恢复公共streamer/插件。不能用循环重新ARM、伪造包头时间、假完成或清busy替代功能。

- 物理AD9361/LVDS始终2R2T；逻辑mask1=RX1+TX1，mask2=RX2+TX2，mask3=2R2T。一个设备内双工同mask/rate，运行或armed时不切换。
- tick为每个物理通道的样本时刻，64位；1R1T/2R2T不改变单位。时间戳边界仍是现有数字源/DAC用户取样边界，不声称为天线口时刻。
- 单会话控制对象共享RF、时间与双向DMA租约，不引入第二个独占设备句柄。
- 保留旧完整包专用API与旧线格式。新能力需新协议/驱动/FPGA三方协商，旧组合显式不支持，未知版本fail closed。
- 沿用现有XPR、run和constrs_1；只修改已有约束文件；新增RTL/IP用Tcl加入。不放宽时序去掩盖CDC/复位问题。
- 不默认RF发射，不自动安装驱动/库，不自动提交、打tag、合并或推送。候选bit与当前可用产物分离。
- 当前实际设备为单台；多设备仿真、单板定时验证和真实多板同步是三个独立验收层次。

## 2. 已有实现与本次证据

### 2.1 RX已有真正的单板源端定时启动

[RX源控制](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/u230/rtl/u230_rx_stream_radio.v)已有START_AT：在源样本tick等于目标T时选取数据；跨过T而缺少该样本会fault。已ARM不代表已经开始采样，命令ACK不等待T。上位机已有timed_start/start_tick，而不是只有立即连续源。

已有[定时RX测试](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/u230/tb/u230_timed_rx_tb.sv)同时检查实际payload与首tick，覆盖mask1/2/3、ACK、armed STOP、迟到、64位进位、目标缺失和ready丢失。本轮在独立输出目录重跑四种复位相位，全部通过。另重跑mailbox、time_control、RX-only time_control、DMA lifecycle、DMA drain共5项通过；合计9次执行。没有修改原测试或RTL，没有上板。本轮证据见[README](../../../verification/u230/iqtaxi-integration-20261117/stream-contract-design/README.md)。已有测试带有继承timescale及部分未接i_ref_clk等警告，不能将其作为全设计无警告/CDC/时序签核。

**这仅证明既有单逻辑设备路径，不证明多台物理设备同时起采或支持下文的新停止/尾包协议。**

### 2.2 起点缺口（2026-11-17，历史）

[前阶段审计](../../../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)确认：

1. RX STOP会丢弃未发布半包，有限采集按整包数而非任意N样本结束。
2. TX没有正常STOP；DMA完成也不代表最后样本已由DAC消费。
3. ring ABI只有SETUP/SUBMIT/REAP/RELEASE/CLOSE，无取消；REAP超时不转移所有权，inflight时CLOSE返回EBUSY。
4. 停源之后，预投递C2H请求可能永远等不够数据。不能先停止源，再假设全部DMA自然完成。
5. 当前没有跨设备prepare/armed/实际结果汇总流程；独立设备的epoch和PPS计数数值相同不是共享同一物理PPS边沿的证据。

传输审查入口：[调度器](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/src/dma_multichannel_core.v)、[真实包传输](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/src/pcie_packet_transport.v)、[SG C2H](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/src/tx_sgmwr_pkt.v)、[ring所有权](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/driver/v3pcie_ring_state.h)。C2H现有队列排空指示不能直接当作新取消的主机内存安全确认。

### 2.3 方案选择

- 只在host增加stop标志/超时：改动小，但不能收回在途DMA，排除。
- 强行reset共享PCIe引擎或无限等待请求自然填满：会影响对端/控制通道，或停源后永远不完成，排除。
- **选择端到端STOP/CANCEL握手**：在源端、真实transport、driver所有权及host终态间建立可验证边界。先包对齐停止，再扩展尾部协议，避免同一候选同时替换全部数据路径。

## 3. 模式与命令模型

开始条件和采样长度相互独立，不把“同步”当成第三种长度模式：

| 开始条件 | 长度 | 意义 |
| --- | --- | --- |
| NOW | CONTINUOUS | 立即启动，到显式STOP/错误 |
| AT_TICK(T) | CONTINUOUS | 到共同T才开始，之后持续 |
| NOW | FINITE(N) | 立即采集/发送N个每通道样本 |
| AT_TICK(T) | FINITE(N) | 同步突发，首样本T，最后样本T+N-1 |

N为每个启用通道的复数样本数，64位且N>0；不能用N=0同时表达“空突发”和“连续”。有限会话必须检查T+N-1溢出。mask3的N不是两路合计2N。内部slot/sample有效性仍需真实核验，timestamp不能修补丢样。

启动命令绑定不可变的本地session generation、时间epoch/采样率代次、mask、开始条件和长度。对时、改rate、改mask、切换参考源须在两方向停止、取消已结算、无armed且队列清理后进行；准备后代次变化使旧计划失效。tick单位换算使用被绑定的rate，不用新rate解释旧数据。

第一阶段不增加任意多个未来burst队列；同方向一次一个会话。多burst命令队列和任意运行中热重配另行设计。

## 4. 状态、正常停止与中止

### 4.1 分离命令接受、源完成、DMA完成和应用终态

逻辑生命周期：IDLE → PREPARED → ARMED/RUNNING → STOPPING → DRAINING → TERMINAL；首次故障锁存错误上下文，并进入清理流程。TERMINAL仅表示本会话可观察的最终结果，成功/停止/取消/错误由reason区分。

- PREPARED：缓冲和配置已验证，尚未源端armed。
- ARMED：源端已接受时间/长度命令，等待T；不是主机写寄存器成功。
- SOURCE_DONE：不再产生本会话新有效RX样本或播放新TX样本；不是DMA可释放。
- DMA_SETTLED：全部被接受请求都已恰好一次终态，且不能再访问它们的内存。
- TERMINAL：SOURCE_DONE与DMA_SETTLED均成立，最终计数/时间戳快照冻结；之后不再给该会话回调。

FLUSH仍是已停止/结算后的清理动作，不用于代替STOP或ABORT。对端运行时只能清理目标方向、通道和generation，不复位PCIe共享引擎或ch0控制通道。

### 4.2 RX正常STOP

radio域接受STOP后选取明确的停止样本边界S（S不包含在采集区间内）；停止后不得再写本会话新样本。已完整包和已捕获半包在支持尾包的模式下均发布，记录实际样本数和最后tick。正常STOP不能静默丢弃已接受样本；第一阶段尚无尾协议时，STOP在下一完整包边界封口（未开始采样则零样本结束），发布明确的包对齐STOP能力，任意样本STOP保持关闭；缺失源样本时进入故障清理，不能无限等包凑齐。

源停止前后协调DMA的有效字节预算：保留完整已发布数据；最后请求可合法短完成，尚未开始的剩余预投递请求取消。不能为了填满请求继续采样或将填充算成真实样本。armed且T未到时STOP得零样本终态，first/last无效；与T竞争由源域定义唯一顺序并回报真实结果。

### 4.3 TX正常STOP

停止接受新的生产者数据，封存已接受的连续样本前缀，显式标记最后有效样本/EOB。已接受前缀按原timestamp播放，最后一个真实样本后DAC回零，返回实际played计数/首末tick。未提交的数据不属于该前缀。空闲、零数据或尚未开始的armed会话有明确零样本结束路径，不必等待未来T再假播放。

不能将暂时无DMA数据当作正常EOB：预期样本到点无数据仍为UNDERFLOW；迟到仍为LATE。停止后若封存前缀不能在调用方deadline内播放完，则停止操作显式超时，可升级为ABORT，不能把未播数据报成已播。

### 4.4 ABORT与超时

ABORT表示尽快在安全边界停源/静音、丢弃未播放或未发布的数据并取消DMA；结果reason=CANCELLED/FAULT并报告有效前缀、丢弃和首次故障。ABORT命令ACK不是完成确认。

“有界停止”是有deadline的完成/错误契约，不是链路失效时仍承诺无限快安全释放。deadline后未得到硬件quiescence，状态为STOP_TIMEOUT/QUIESCING，禁止复用缓冲和新会话；仍保留租约、设备引用和DMA映射。关闭或析构不能在硬件可能访问时unmap；交由受控恢复/设备移除路径隔离。不得循环无期限等待，也不得悄悄报告stop成功。

幂等STOP/ABORT和并发REAP/SUBMIT按锁和generation线性化：取消封口之后的新SUBMIT拒绝；封口之前已接受的请求必须出终态。重复stop观察同一完成记录，不生成第二次完成。

## 5. DMA取消与安全确认契约

### 5.1 取消域和每请求终态

取消范围为(direction, DMA channel, ring generation)，不等同于物理RF通道mask。第一版采用整个ring会话的CANCEL_ALL，避免不必要的随机单tag重排序；仍要求每个已接受tag恰好一次终态。

- 未调度请求：不启动，返回CANCELLED、actual_bytes=0。
- 正常完成与取消竞争：以硬件线性化点确定一种终态，不双报、漏报或跨generation复用tag。
- 已活动请求：停止发起新事务，在安全事务边界结算；允许可说明的部分长度。
- 每项结果包含请求identity、requested/actual_bytes、终态原因及generation。DMA字节数不直接等于有效IQ样本数；协议adapter只交付完整有效数据及明确尾部。
- 有限长度正常短完成、正常EOS结算与总线错误必须区分，不能继续沿用“长度不同一律EIO”判断。

### 5.2 已发PCIe事务不能靠复位撤销

1. SG描述符读取、H2C数据MRd和C2H写入都纳入账本，包含排队头/数据、仲裁输出、tag排序和硬IP已接受事务。
2. H2C取消后停止新的MRd；已发MRd继续接收所有Completion并归还tag，取消数据可丢弃但不能通过反压永远堵塞Completion。SG描述符MRd同样处理。不能让旧Completion匹配新的会话。
3. C2H在发出MWr头之前必须保证该TLP整个payload已经可用并被保留；实现如不满足须增加相应staging/准入互锁。取消不能截断已对外承诺的TLP，也不能等待已停源继续补数据；头未发可撤销，头已发须完整送出保留的payload，然后禁止新的TLP。
4. 等待所有相关头/数据经过最终TX仲裁和硬IP握手，不能只看上游FIFO empty或延时若干拍。
5. C2H还必须证明先前posted writes在主机可见后才发出可释放确认。首版Linux采用两阶段结算：硬件在上述条件成立后置带generation的HW_QUIESCENT；driver从同一PCI function的该确认寄存器执行有序readl（不能readl_relaxed、缓存读或其他设备的BAR读），返回值必须核对目标generation，再执行适当DMA读屏障后才发布DMA_SETTLED。按现有TC0/关闭Relaxed Ordering与IDO的排序条件，使用Linux文档明确的PIO读响应对先前DMA writes的排序保证。先在最终TLP握手之后才可置位，主机读不能冲刷尚未由FPGA发送的写入。详细ABI与测试必须验证此顺序，不能只测试host轮询变量。
6. 所有在途读归零、硬件不再出流、有序读完成且终态资源已保留，才发布DMA_SETTLED。链路/确认读超时保持隔离，不释放映射。若后续平台不满足该PIO排序契约，必须单独实现经验证的DMA read fence等替代方案；不能跨平台直接宣称支持。首版不额外增加fence MRd/tag分配通路。

这里定义的是新实现必须满足的条件，不声称现有engine_done已经提供HW_QUIESCENT或driver已经提供取消结算。实现前先用真实transport testbench而非仅上层引擎模型验证该路径；验证不通过则能力保持false。

### 5.3 ABI与资源

新增独立版本/长度的能力、取消和结果查询接口，不改变现有ioctl结构大小/含义；现有GET_INFO和ring v1仍可用。新寄存器映射、事件编码和ioctl号在详细ABI任务中先完成占用清单和冲突测试再登记，**本文不预占未知空洞**。不能在+0x60..+0x74现有队列寄存器上覆盖新控制。

完成队列须为所有已接受请求预留终态容量；CANCEL_ALL不得因软件尚未REAP而丢终态，故可分批排出且保留pending，不能一次强塞事件FIFO。终态在驱动确认之前持有请求身份。确认后才可推进generation/重新setup。

libv3pcie、驱动和FPGA能力联合查询；缺任何一层时取消/开放式流保持关闭，不用BUILD_ID猜兼容。安装替换时必须记录正在运行的module、bit和加载的库路径，不能只比源码版本。

## 6. 精确N样本与尾包协议

优先保持旧16字节头/完整包模式不变；新增显式协商的U230扩展包模式，不挪用旧24位length高位或把DMA TLAST解释为业务EOB。该扩展不是对M300/E系列协议的全局修改。

扩展包头采用两个128bit拍（32字节），逻辑字段包含：可区别于旧格式的type/version、wire_bytes、header_bytes、valid_samples_per_channel、flags(SOB/EOB/ERROR)、packet sequence、session generation、channel_mask、first_tick。时间epoch/rate等不可变上下文由session描述提供；字段编码和新type编号由该阶段协议契约任务冻结后实施。

- 每包最多4096字节；wire_bytes=32+align_up(4*C*n,16)，C=启用通道数，n为本包每通道有效样本数。无空payload数据包；零样本终态走控制完成记录。
- payload保留现有物理通道顺序与RX/TX各自I/Q字序。mask2选择物理第二路，不重命名成RX1/TX1。
- 末拍为16字节总线对齐可做显式padding，padding字节清零但**不**计入n、时间跨度或DAC播放；这不是静默补齐用户样本。接收端须校验长度、mask、n和flags一致。
- 有限采集源端计数到N立刻封口，不继续采样再由主机截断。无gap时每包末tick=first_tick+n-1，整会话last=T+N-1。
- 正常RX STOP发布已捕获尾部；TX EOB精确到最后有效样本。旧专用路径仍只支持原有整包限制，不能收到新包却按旧协议猜解析。
- 跨DMA的包由有界adapter解析，不能把尚未完整的包作为用户数据；取消/错误的残缺包明确丢弃并计数，不伪造正常结束。

第一阶段包对齐STOP若先交付须单列能力和限制；arbitrary_tail与精确任意N保持false直到本阶段端到端通过。

## 7. 多设备同步：共同未来T，而非主机同时调用

### 7.1 时间一致与频率一致分开

当前time source支持GPS/外部/内部PPS选择；clock source用于本地晶振测量/驯服。PPS对齐epoch，频率参考约束长期漂移。内部PPS来自各自本地时间，不是跨设备同步参考；GPS PPS存在也不等于GPS UART UTC/fix有效。

各板设置相同tick不自动证明相同物理时刻。必须指定共同PPS边沿/参考来源，检查下一PPS装载执行记录，并保存校时token与会话时间上下文。每板PPS_count/applied_count/epoch是本地计数，不能要求数值相等就当作同一次物理边沿。若不能确认同一边沿，不发布“已物理同步”的状态。

各板rate须可兼容，首版严格要求相同rate；每板可有自己的配对mask，样本计数仍按每通道。当前无外部10MHz输入，GPS驯服仅提供可测稳定度，不能承诺采样时钟相位完全一致、零物理偏差或RF相干。PPS跨域资格确认、样本边界量化、链路/LVDS/RF固定延迟应独立测量与标定。区分“共同tick定时启动已验证”和“物理偏差在指定容限内已验证”。

### 7.2 协同流程

1. 为每个设备取得独立共享会话；查询真实时间、参考、采样率/代次和流能力，确认均idle且无旧DMA。多卡发现仍须真实ID，不能虚构第二台设备。
2. 在同一可识别PPS边沿装载目标时间；预先完成所有设备armed确认，等待各自applied token完成，再验证时间有效和参考状态。不能用顺序set_time_now假定同时对时；主机若错过边沿则重做，而非默认成功。
3. 准备RX所有接收buffer和处理资源；TX提前准备足够真实样本及启动所需数据。PREPARED不代表已armed。
4. 选T=max(各板当前tick)+lead，lead包含主机顺序发命令、DMA预取/跨域和安全裕量；同时满足每板支持的调度窗口。现专用RX最多提前4秒，协调器不能绕过这个已知限制。
5. 对每板发AT_TICK(T)，获取各自源端armed确认，记录设备身份/generation/epoch/T。允许主机顺序调用，只要都在deadline之前确认；主机线程调度不决定首样本时刻。
6. T处各板独立源端触发。RX首个真实样本必须tick=T；TX首个DAC有效样本必须tick=T。如果源样本/数据未就绪，明确LATE/MISSING_TARGET/UNDERFLOW，不能重标记时间或自动推后。
7. 汇总每板实际first/last、count和终态；只有全部满足共同T且各自N正确才给group success。控制ACK、DMA完成或相同包头不足以通过。

首版协调器通过非阻塞prepare/arm/status接口组织现有单设备会话，不另建一套设备控制实现；后续Soapy等复用这一硬件时间语义，不要求应用同时启动线程。

### 7.3 多设备提交不是原子事务

某板arm失败时，协调器立即向其他已armed板STOP/ABORT并回收，但不能保证命令在T前赶到所有板。必须报告每板armed/started/实际结果及group failure，不能声称全体未启动。T前无数据的取消有零样本终态；T后取消如实报告有效前缀。

时钟源丢失、GPS holdover或时间有效性变化保留带tick的状态事件；默认严格group策略失败并请求安全停止。仅测量/允许降级模式须显式选择，不能悄悄继续报告已同步。参考状态轮询也不能代替物理时间偏差测量。

## 8. 上位机结果与错误

新增session/terminal扩展而不破坏旧Device/DataStream虚表。完成记录至少包含：设备identity、方向/session generation、epoch/rate/mask、requested/accepted样本数、captured/played样本数、已交付样本数/丢弃数、first/last有效位和tick、reason、首次error_tick、DMA已结算状态。方向不适用字段必须标无效；RX捕获数可能大于已交付数，TX已DMA数可能大于已播放数，不能用一个count混淆。

错误至少区分LATE、MISSING_TARGET、RX_OVERFLOW、TX_UNDERFLOW、REF_LOST、CANCELLED、STOP_TIMEOUT、DMA_ERROR、STALE_GENERATION和UNSUPPORTED。硬件首故障不被后续取消覆盖。调用方超时不抹掉持续查询的状态。

read/write阻塞者在stop/fault时被唤醒，回调不在控制锁内执行；stop从回调调用的重入行为要显式拒绝或排队，不能锁死。线程退出、析构和peer fault隔离要有单独测试。只有硬件/驱动门通过后才启用公共streamer能力；Soapy/GNU Radio依赖仍保持关闭。

## 9. 分阶段实现与放行门

本架构拆成独立实现批次，不一次性同时更换全部协议：

### A：停止与传输所有权（最先开发）

先冻结ABI映射/事件/能力契约并写失败测试，再实现ring CANCEL_ALL、真实transport quiescence及driver有序结算、TX STOP和方向隔离，最后接上位机生命周期。可先包对齐，但必须明确拒绝任意尾样本；超时隔离、终态恰好一次、buffer释放和旧组合回归是硬门。仅engine模型通过不能放行真实transport。

### B：精确突发与任意尾部

冻结扩展包编码/版本，先写N边界和逐样本测试，再扩展packetizer/player/CSR、driver短完成和host adapter。三种mask覆盖N=1、2、总线拍边界±1、包边界±1、多包和大计数/溢出。有限NOW/AT_TICK、连续STOP尾部、EOB后无额外DAC样本均须通过。

### C：多设备协同与定时RX/TX

非阻塞prepare/armed/terminal公共扩展、group协调、未来T计算和失败回滚。双实例仿真给不同主机命令到达时刻及独立DMA回压，**从payload源索引和DAC消费事件**比较首tick=T，而非只比较包头。

同时验证：共同PPS/不同相位、PPS边沿错一秒、时间未applied、rate/代次变化、target前/后命令、某板未armed、T前/后取消、参考丢失、64位进位。物理PPS量化产生的偏差须报告，不能在仿真中直接给两个tick计数器相同初值冒充已验证对时。

### D：候选构建与板测

沿用当前Vivado工程生成独立候选、记录全部源码/约束/驱动/库hash和时序报告；先单板数字安全回归、重复启停/取消、三种mask有限/连续/尾部、PPS/定时，再在有第二台实际设备及可确认共同参考时做真多板采集/发送比较。没有第二台设备只能标“仿真通过、真实多板待验收”。RF发射需单独安全配置，不默认天线发射。

现有候选全局STA仍有违例，历史单板成功不扩展为生产时序签核。保留原bit/DCP/报告/仿真和Task1/2/3证据。只有A/B/C对应能力和实际验收门通过后，才逐项恢复旧Task3/4/5/6；用户确认后才能提交。

## 10. 设计轮历史交付状态与后继

设计轮只交付架构文档、历史入口更新、只读源码核对和9次既有仿真回归。不修改RTL、驱动、公共API或实际设备，不构建/下载新bit，不安装库，不提交。

用户随后已确认本架构并要求FIFO优先评估Ettus、先仿真。现已执行[A1组件计划](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/superpowers/plans/2026-11-17-u230-stream-stop-a1-components.md)：取消guard与Ettus终态FIFO完成组件仿真/既有回归；尚未接入真实transport/driver/host，取消能力保持关闭。[本批证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/stream-stop-components-20261117/README.md)。下一批冻结真实ABI并接A2传输账本，不把本架构文档当作已分配的寄存器/ioctl编号；B/C仍逐阶段推进。

## 11. 参考依据与适用边界

- 本地UHD `host/examples/rx_multi_samples.cpp` 93–106行、137–139行：对时与未来time_spec的RX命令。目录：`/home/wcc/mp_demo/UHD-Firmware/ettus_uhd/host/examples/rx_multi_samples.cpp`。借鉴接口语义，不复制CHDR/RFNoC路径。
- 本地UHD官方源码文档 `host/docs/sync.dox`（本轮读取并归档hash）：PPS与频率参考分工、下一PPS校时、RX stream command与TX metadata指定未来时刻；它不是U230已有多板能力的证明。在线手册本轮请求返回HTTP403，未当作已读取来源；实际使用本地文档及示例源码。
- Linux 6.8官方Bus-Independent Device Accesses的Accessing the device段，以及MSI Driver Guide的Why use MSIs段（本轮获取原文并归档hash）：PIO读响应对既有DMA writes的排序及有序MSI语义。选择driver有序PIO结算是本设计对当前Linux/TC0条件的应用，仍需实际RTL和driver联合验证，不能只凭规范放行当前实现。


## 12. A2.1真实transport账本进度（2026-11-17）

本批已将engine级在途账本接入实际tag sorter、TX仲裁和正常DMA完成路径：读请求从tag分配计到该tag的最后一个Completion输出被实际消费；完整MWr从头入队计到硬核TX最后拍valid&&ready。C2H整体完成去掉7拍空窗；计数溢出/下溢sticky fault阻止drained。SG内层descriptor-queued完成仍只表示入队，未混同整体完成。

[实施计划](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/superpowers/plans/2026-11-17-u230-stream-stop-a2-transport-ledger.md)、[真实通路/负向测试/回归证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/stream-stop-transport-ledger-20261117/README.md)。四读owner、两写owner已有真实证据；它们尚未绑定ring generation、取消准入/未发请求账本和不可丢终态credit。**不是HW_QUIESCENT/完整STOP/CANCEL，也不是主机内存fence。** 未修改driver/host功能与ABI，dma_cancel/bounded_stop/公共streamer能力继续关闭。没有综合、重建/下载bit、修改XDC、安装或提交。后继A2.2接scheduler和ring scope，随后才是driver有序PIO结算；B/C验收未扩展。

## A2.2 实现记录（2026-11-17，候选验证中）

生产transport已接入按方向/通道/generation取消：完整MWr排空、未承诺部分包丢弃、已提供MRd VALID保留和已分配Completion消费。现有terminal格式新增error4/actual0，不宣称保留部分IQ。驱动新增独立ioctl12：取消终态先SETTLING，匹配HWQ后同function有序PIO及DMA barrier才归还；REAP睡眠释放file-direction mutex。低层host新增查询、取消及DAC边界ABORT接口，旧驱动/bit/库显式拒绝。TX ABORT不是正常EOB，也不释放DMA。

新BAR/CSR与清理顺序见[U230_DMA_CANCEL](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/U230_DMA_CANCEL.md)。本批证据及最终板测状态见[README](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/stream-stop-ring-cancel-20261117/README.md)。完整U230仿真、生产transport取消与历史矩阵、驱动5项及host16项离线回归已通过；bit/板测以证据目录最终结果为准。

现有receiveRxStream/transmitTxStream异常路径尚未自动接入这些低层接口，不能因此宣称公共streamer safe cancel；Task4/5/6仍暂停。后续顺序：统一应用源停止/取消/结算/FLUSH生命周期及故障恢复 → 任意N尾包/有限与连续模式 → 多设备prepare/armed/实际首样本结果协调 → 通用streamer和插件。单板同tick定时结果不能替代物理多板同步验收。

A2.2普通候选板测更新：2052201f已生成，但重复下载后BAR能力均读0xffffffff，新旧driver无法绑定，尚无新增取消实板通过证据。新driver+旧2052201e控制通过；已恢复旧bit/driver并回归mask1/2/3 RX。继续BAR观测定位，完整公共STOP与插件安全门保持关闭，最终结果见本批证据README。


正常 RX STOP 的源端已增加独立包对齐入口：已有完整包不丢，正在组装的一包只补到原边界，停止后不再开启下一包；源缺样不伪造尾包。RTL 仿真覆盖三种 mask、背压与停止/复位竞争。该阶段生产 CSR 尚未开放该入口；后续 `20522033` 已连至 FPGA CSR/AXIS，见下方更新。见[源端验收记录](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/rx-packet-boundary-stop-piuggq/README.md)。


### 2026-11-20 包对齐 STOP 已接至 CSR / 应用 AXIS

`20522033` 引入 RX command `8` / feature `0x4000`（FPGA 能力，旧 STOP `2` 不变）。源冻结最终已发布包数和写指针；PCIe 用户域只在尾包 TLAST 实际交付后报告 DRAINED，不能以滞后的 CDC empty 作为尾包依据。STOP 在 ARMED 且目标尚未开始时可以返回零包。定时/背压/复位/故障尾包回归及最终网表门禁已通过；候选未上板。见 [证据](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/rx-stop-axis-fence-07yTpt/README.md)。

仍缺 §4.2 的 transport/驱动后半段：接到最终包边界后，保留并发完已承诺 MWr，只允许唯一一个显式标识的正常短完成；取消剩余未用请求，按实际写入长度和 generation 做有序结算。不得以旧 `TLAST`（单个 IQ 包边界）直接缩短 DMA，不得用错误补零或让任意长度不匹配被当作成功。下一阶段验收要区分：无数据且 DMA 尚未取件、恰好填满一个 DMA、最后一笔仅承载完整 IQ 包的短完成，以及已有 MWr 被 PCIe 背压时的尾部排空。当前 DRAINED 不等于 DMA_SETTLED，公共 streamer 继续关闭。

**正常 RX STOP 后半段基线（2026-11-20）：** [真实 SG transport 定向仿真](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P3/userclk2-engine-metadata-lcOesv/rx-sealed-prefix-baseline/README.md) 在 ch1 预投一个 8 KiB 请求和一笔 surplus，源仅交完一帧 4 KiB。MWr 尾拍背压 80 拍后 16 个完整 TLP 写出、1024 DWORD 位精确、账本为零，但仍无成功终态；CANCEL 只生成两条 `actual=0/error=4`。实现顺序：在 `userclk2` 把已冻结的源结束转换成**有序、单独的 EOS**（允许晚于最后一拍，不借用 IQ TLAST）；SG transport 根据真实接受长度封存/提交最后 payload，保留已承诺 TLP，停止发起新 descriptor MRd，并等两个账本排空；core 给同一 generation 的最后 owner 生成显式正常短完成，剩余未用请求各自取消，驱动完成有序 fence 后才可 REAP。不能给这段既有 CANCEL 试验改名为正常短完成。
