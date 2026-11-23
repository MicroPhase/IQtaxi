# U230 IQTAXI 上位机集成实施计划

> 执行方式：`superpowers:executing-plans`，当前会话顺序推进，不自动派生子代理。每任务按复现 → 最小修复 → 回归 → 同步文档和证据执行；提交必须另获用户明确确认。以下验收矩阵区分已通过范围与尚未满足的原始条目。

**Goal:** 将已有 U230 专用控制/有限收发接入 IQTAXI 公共设备和真实可支持的流/时间能力，继而接入 SoapySDR/GNU Radio。

**Architecture:** 独立 U230 后端持有一个现有 U230ControlDevice，公共可选能力扩展不改旧设备虚表，插件使用该共享会话。先证明生命周期/取消/尾包边界，再发布流能力。

**Tech Stack:** Linux C++17、CMake/CTest、libv3pcie、SoapySDR、GNU Radio；不修改 RTL 或内核 ABI。

**Spec:** [集成设计](../specs/2026-11-17-u230-iqtaxi-integration-design.md)。

> **后继前置（2026-11-17）：** FPGA/驱动停止与 DMA 取消、精确突发和多设备共同 T 启动由已确认的[跨层设计](../specs/2026-11-17-u230-stream-stop-burst-sync-design.md)单独跟踪；本计划的 host-only 约束不适用于该跨层工作。

## 2026-11-23 验收矩阵

| 任务 | 已验收范围 | 未收口范围 |
| --- | --- | --- |
| 1：工厂 | [Linux ON/OFF、实板身份、租约](../../../verification/u230/iqtaxi-integration-20261117/task1/README.md) | Windows 未构建。 |
| 2：公共控制 | [Linux 公共 RF、时间、PPS/参考](../../../verification/u230/iqtaxi-integration-20261117/task2/README.md) | 不等于全频段 RF 签核。 |
| 3：生命周期 | [`2052203c` 专用 STOP 18 轮、单侧重开 12 轮、真实 RX 超时和同代次恢复 5 轮](../../../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md) | 真实 TX 结算超时和缓冲区所有权；异常生命周期未整项签核。 |
| 4：公共 streamer | [包对齐公共 RX/TX、共用租约、三 mask × 三 STOP 顺序、满速约 10 s](../../../verification/u230/iqtaxi-integration-20261117/app-tx-2052203c-20261121/README.md) | 精确任意样本尾部、公共层完整定时语义。 |
| 5：SoapySDR | [立即激活双工、格式和通道组合、重复启停](../../../verification/u230/iqtaxi-integration-20261117/app-tx-2052203c-20261121/README.md)；[Gqrx 4 MS/s 接收、调谐与 WFM 录音](../../../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md) | 定时激活、突发标志；不把 4 MS/s 结果外推到满速。 |
| 6：GNU Radio | [原生 C++ 收发三轮 60 s](../../../verification/u230/iqtaxi-integration-20261117/grc-native-2052203c-20261123/README.md)；[简洁 2R2T 的 FFT 短测及失败](../../../verification/u230/iqtaxi-integration-20261117/grc-simple-2052203c-20261123/README.md)；满速轮次均为 TX Muted。 | `rx_time`/断点标签、定时/突发；中心频率和采样率会自动应用但需停流，RX 带宽仅启动时设置。 |
| 7：发布 | 已有应用实板记录和开发检查点，尚未放行。 | 按下方发布门禁验证固定组合；真实多板同步、外部参考及射频签核另记。 |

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

- [ ] 写红测试：第二方向匹配加入/冲突拒绝、停止唤醒、未完成DMA超时、反压、并发stop、析构与错误隔离。
- [x] 对照现RX/TX CSR和ring ABI逐项验证“持续运行、停止、取消、排空、完成、尾包”能否表达，写 `verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md`。
- [x] 完成不能表达路径的关闭分支（完整状态机/取消未实现）；明确关闭能力，保存复现和阻塞项，停止依赖该能力的Task4/5/6，不自动换bit或以超大计数绕过。
- [ ] 运行lifecycle与既有queued-pump/fault测试；确认每个超时路径均可证明buffer所有权或进入Faulted。
- [x] 更新生命周期文档和当前能力矩阵，明确后续任务可执行范围。

**Task3检查点（2026-11-17）：** [能力审计](../../../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)与[证据](../../../verification/u230/iqtaxi-integration-20261117/task3/README.md)。RX有源STOP/limit=0，但ring无取消且STOP可能留下不足长度的预投递请求；TX无正常STOP。有界停止、开放式流、任意尾样本及公共streamer保持false；Task4/5/6暂停，不能将本任务整体标成通过。实际交付同会话只读`getStreamCapabilities`，有限pump回压/timeout/错误所有权回归、跨方向fault隔离；修复RF idle检查漏掉CSR v2及RX pending。Linux ON16/OFF11项CTest及驱动3项离线测试、板上2052201e只读能力/安全检查归档。首项中的匹配加入/冲突、反压、有限DMA超时已覆盖；stop唤醒/并发stop/运行中析构等公共生命周期仍不支持，故该项与完整lifecycle验收仍未勾选。没有创建占位session、修改RTL/ABI/bit或提交。

## Task 4：通用streamer、拆包/拼包与时间（依赖Task3通过）

**文件：** 新增 `src/driver/U230/u230_rx_streamer.hpp/.cpp`、`u230_tx_streamer.hpp/.cpp`、`u230_stream_codec.hpp`、`tests/u230_streamer_test.cpp`；修改Task1后端/CMake，复用现 `u230_iq_protocol.hpp`。

**接口约定：** 适配现rx_streamer/tx_streamer，原生tick贯穿；物理通道列表固定映射mask；分包输出首样本tick=包tick+已消费采样时刻数。应用buffer无需等于1020/510样本；未支持的非对齐burst明确拒绝。

- [ ] 使用既有IQ向量写mask2、双路解交织、跨包部分读取、buffer不足、CS16/CF32尺度、I/Q方向、tick进位/溢出的红测试。
- [ ] 实现有界buffer与格式转换，验证TX字序不能直接复制RX；记录fullScale和不可表示输入的处理。
- [ ] 实现开始/停止/定时/状态错误映射，仅打开Task3审计支持的模式；非对齐尾包不静默补零/丢样。
- [ ] 运行新增streamer和现协议/pump/metadata回归；输出逐样本比较和时间校验结果。
- [ ] 更新格式、尾包、超时/错误和时间语义文档及原生使用示例。

## Task 5：SoapySDR适配（依赖Task1/2及可用的Task4能力）

**文件：** 修改 `src/soapysdr/IQTAXI/Registration.cpp`、`iqtaxiDevice.hpp`、`iqtaxi_Settings.cpp`、`iqtaxi_Streaming.cpp`、`CMakeLists.txt`；新增 `tests/u230_soapy_contract_test.cpp` 和 `docs/U230_SOAPYSDR.md`。

**接口约定：** `driver=U230_PCIE,device=U230,addr=0`；不改既有UDP/M300发现语义。hardware time/last PPS/next PPS、source和reference状态通过Task2能力映射；flags/timeNs/numElems严格验证。返回实际支持的格式/通道/速率，不猜范围。

- [ ] 写find/filter/错误身份、同设备单会话、mask冲突、HAS_TIME/未知flag、overflow/underflow、非对齐END_BURST和last-PPS无效状态红测试。
- [ ] 按当前已安装Soapy头文件核对接口签名/flags，最小实现注册/控制/流/时间映射；不把status/dma完成冒充实际播放完成。
- [ ] 单独启用插件构建并运行contract测试、Soapy枚举与probe；插件缺依赖或未构建明确记未验收。
- [ ] 记录实际模块/共享库路径，测试选择第二物理通道和重复启停；更新命令、限制和状态矩阵。

## Task 6：GNU Radio适配（依赖公共后端能力，不复制底层）

**文件：** 修改 `src/gnuradio/lib/device_context.h/.cpp`、`rx_source_impl.h/.cpp`、`tx_sink_impl.h/.cpp`、`src/gnuradio/include/gnuradio/iqtaxi/rx_source.h`、`src/gnuradio/include/gnuradio/iqtaxi/tx_sink.h`、`grc/iqtaxi_rx_source.block.yml`、`iqtaxi_tx_sink.block.yml`、`CMakeLists.txt`；新增 `tests/u230_gnuradio_contract_test.cpp` 和 `docs/U230_GNURADIO.md`。

**接口约定：** Source/Sink共用Task1会话，保留旧产品/参数兼容；用物理channel列表区分CH0/CH1单路。rx_time/对应元数据与真实首tick一致，sink不忽略不支持的定时/burst标签。

- [ ] 写共享会话、mask2映射、两方向冲突、首样本/断点时间标签、流图停止退出worker的红测试。
- [ ] 核对本机GNU Radio头文件/绑定版本后实现参数与标签适配；不以M300名称判断U230，也不重复打开设备。
- [ ] 启用插件构建，运行contract测试及无GUI流图；记录数据量/时间戳/退出和线程清理结果。
- [ ] 更新GRC选项、用法、兼容性和限制；UHD保持后续任务，不能顺带宣称已支持。

**2026-11-20 应用接入进度**

当时验证了公共 RX 和经 `gr-osmosdr` 的 Soapy 接收，是历史结果。公共 TX 和 IQTAXI 原生块的后继实测见页首矩阵。[当时的应用实测](../../../verification/u230/iqtaxi-integration-20261117/app-rx-20261120/README.md)

## Task 7：统一实板验收与文档归档

**文件：** 新增 `src/example/u230/u230_device_stream.cpp`、`verification/u230/iqtaxi-integration-20261117/README.md` 及结果；修改 `src/example/CMakeLists.txt`、两仓库状态索引和本计划。

- [ ] 只读preflight记录实际设备、bit/驱动/库身份及安全状态；默认不换bit/驱动、不外部RF发射。
- [ ] 按mask1/2/3测试有限收发、定时首tick、实际已支持的连续流、重复启停、停止超时及PPS状态；记录真实样本数/时长，不满足模式直接报告不支持。
- [ ] 分别运行原生、Soapy、GNU Radio真实入口；Gqrx单列检查安装桥接链路和实际收听，未执行不勾选。UHD/srsRAN/OAI不计本阶段已验收。
- [ ] 新旧测试回归并核对U230 OFF构建；归档日志、命令、退出码、未提交输入哈希和所有失败。
- [ ] 同步本计划、设计、用户文档与两仓库状态；停止RX/TX、静音并核对最终安全状态。等待用户确认，不提交。

### 发布前按此顺序执行

- [ ] **固定运行身份。** 在新一轮复测前记录运行时 BUILD_ID、bit/DCP 哈希、模块 `srcversion`/哈希、实际加载的 `libv3pcie`、IQTAXI 和插件路径/哈希、工作树输入、内核、采样率、mask、TX Muted 与板卡初始状态。工程保存的 generic 不算板上读回。
- [ ] **分别归因三种失败。** Ring 分配记录方向、slot 数/大小、失败 errno 和内核分配日志；应用 RX 溢出同时采集 ring REAP、应用 FIFO 高水位和 GNU Radio 消费服务间隙；TX 欠载在同一故障保留实际提交、DMA 进度、播放器 commit（含历史第 33 包边界）和 DAC valid。每种失败保留独立对照，不能凭一次成功复跑关闭。
- [ ] **实测 TX DMA 结算超时和恢复。** 在 TX 静音、有真实在途描述符，并能受控推迟结算的条件下触发超时；记录 generation、映射、终态和清理前播放快照。超时后不得提前 FLUSH、释放或复用未结算缓冲；证明每笔请求只产生一个终态，确认结算后新代次才能重开，并验证运行中 RX 不出现间断。缺少可控实板触发手段则保持未验收；应用断供与软件故障注入不能替代。
- [ ] **同一候选跑满速阶梯和恢复矩阵。** 先跑 1 分钟功能压力、再 10 分钟满速；最终在空闲和固定 CPU/内存压力下各跑一轮 60 分钟，两轮均加入本地状态与定期 SPI/AXI 控制。记录吞吐、控制和服务间隙、丢失/重复/错序、时间断点、溢出、欠载。核对冷启动、重枚举、回滚，保存每轮命令、退出码、失败和最终空闲/静音读回。完整门槛见 [P4 路线图](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/superpowers/plans/2026-11-07-u230-sdr-roadmap.md)。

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

每个新增测试首次必须观察预期失败，再观察实现后的通过；CTest注册不能让0测试冒充成功。Task3硬件表达能力检查点未通过时，保持依赖项未勾选并调整设计，不跳过检查开始插件无限流测试。旧FPGA文档中的60分钟满速/压力目标继续保留为独立验收，不用本计划短测替代。
