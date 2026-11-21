# Task3：U230 流生命周期与 DMA 所有权能力审计

日期：2026-11-17。**检查点结论：未通过开放式流/有界停止门槛，Task4/5/6 暂停。** 本轮交付能力查询、有限路径防回归与 v2 RF idle 互锁修复，不交付完整异步流状态机。没有修改 RTL、内核 ABI、安装库或 bit。

## 1. 实际能力，而非接口名称

只读实板查询当前 2052201e：RX CSR v2/features `0x3e03`，TX CSR v2/features `0x1f`。GET_INFO 及这四个寄存器由同一个 Device 控制会话读取，无 RF 初始化、IQ DMA、STOP、FLUSH 或复位。

| 项目 | RX | TX | 对外结论 |
| --- | --- | --- | --- |
| 已知包数有限会话 | 有；packet_limit=N | 有；最后一个包的最后样本带 session_last | 保留专用 API，不等于公共 streamer |
| 持续源数据 | limit=0 可持续到 STOP | limit=0 不产生 session_last，不能据此正常终止 | 只有底层表达；不是已交付的开放式应用流 |
| 立即/定时启动 | ARM=1 / START_AT=3；源样本边界 | START=1；按包头 tick 播放 | 保留既有有限收发 |
| 正常源 STOP | CMD_STOP=2，进入排空 | CSR 只接受 1/6/7，无正常 STOP | 不支持配对双工的有界停止 |
| 排空 / FLUSH | 完整包排空至 DRAINED，再 CMD_FLUSH=7 | 播放 done/fault 后 FLUSH=7；不能中止正常 busy | 不能用 FLUSH 当取消 |
| DMA 请求取消 | ring ABI 无 CANCEL/ABORT | 同左 | 不支持 |
| 在途请求的等待超时 | REAP 返回 ETIMEDOUT，所有权不变 | 同左 | 不能释放/重投/假完成 |
| 任意长度尾样本 | STOP 丢弃未发布半包；无尾部有效样本计数 | 固定完整包，无任意样本数 EOB 协议 | 任意尾包保持关闭 |
| 通用 streamer、连续流、有界 stop | 未发布 | 未发布 | false；不返回成功的占位 streamer |

能力查询不是 readiness，也不保证 ring 分配或未来调用成功。`finite_*`/`timed_*` 表示已审计 CSR 版本/特征满足专用路径的硬件前提，不表示工厂通用流已接通。未知版本不猜兼容；仅 BAD_ADDRESS 表示缺失 bank，其余远端/传输/协议错误向上传播。当前 ring ABI 无法动态查询新取消能力，未来即使换 bit，也不得仅凭陌生 feature bit 打开能力。

## 2. 源码证据

以下是当前工作树（非 HEAD 的假设版本）；哈希见本任务 before/final-inputs 与原候选 source manifest。

- [RX CSR](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/u230/rtl/u230_iq_rx_stream.v)：CMD_ARM/STOP/START_AT/SNAPSHOT/FLUSH 常量、CSR `0x20` 包限额、`0x3c` 接受条件、RUNNING/ARMED→DRAINING→DRAINED。STOP 的 ACK 是命令执行，不是 DMA 释放。
- [RX 源边界](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/u230/rtl/u230_rx_stream_radio.v)：STOP 传递到采样队列，冻结命令回复及包计数。
- [RX 包队列](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/u230/rtl/u230_rx_packet_queue.v)：`packet_limit=0`、完整包才推进 write_binary/committed_packets；stop 清 sample_index 并舍弃未发布尾包，已提交槽保留。
- [TX CSR](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/u230/rtl/u230_iq_tx_stream.v)：CSR `0x3c` 只接受 1、6、7；正常 busy 不接受 FLUSH。没有可提交的 STOP 命令。
- [TX 包队列](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/u230/rtl/u230_tx_packet_queue.v)：session_last 仅在非零 packet_limit 对应最后包生成；DMA TLAST 与 IQ 业务包终止无关，不能借用 TLAST 表示任意 burst 尾样本。
- [TX 播放器](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/fpga/u230/rtl/u230_tx_timed_player.v)：定时、正常 last、late/underflow/fault 是不同结果；不能主动制造欠载当正常 stop。
- [ring ABI](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/driver/v3pcie_driver.h)：V3_RING_SETUP/SUBMIT/REAP/RELEASE/CLOSE。RELEASE 只归还 USER 槽，不是取消 QUEUED 槽。
- [ring 状态](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/driver/v3pcie_ring_state.h)：FREE/USER→QUEUED→COMPLETE→USER，短完成为 EIO；timeout 无所有权转移。
- [内核 ring](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/driver/v3pcie_rx_ring.inc)：REAP 的 timeout 返回不改状态；close 在 inflight!=0 时 EBUSY；file release 留下 orphaned in-flight memory，由 device ref 保留直至移除时隔离后释放。remove 的前提是调用方已禁止 bus mastering/卸载中断，不是建议在正常应用中自动 remove。
- [用户库](/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/driver/v3pcie.c)：ring_close 必须内核 CLOSE 成功才 munmap；fpga_close 关闭映射/文件不构成 DMA 取消确认。
- [控制与有限收发](../../../../src/driver/U230/u230_control_device.cpp)：RX 预投递后 ARM，正常核对完成/DRAINED/count 后 FLUSH；TX 核对 DMA 后还核对播放器 done/count/first/last；异常置 `_iq_fault`，两方向拒绝再次 IQ 操作，仍允许只读诊断。没有 public stop/cancel API。

## 3. 为什么不能只补软件状态机

可确定的反例（由协议推导，**本轮没有在实板故意制造挂起 DMA**）：

1. 应用预投递多个 RX 请求，每个请求需要若干完整 4096B 包。
2. 在某个包中途 STOP；源只保留已经提交的完整包，未发布半包丢弃。
3. 剩余数据可以少于当前请求长度，或者请求队列后续条目完全没有数据。正常 STOP 不为每个剩余请求生成独立 DMA cancel/completion。
4. REAP 超时不释放 QUEUED；CLOSE 的 inflight 检查返回 EBUSY。即使源显示 DRAINED，也不能证明 DMA 已不再拥有缓冲。

TX 另有独立缺口：未知结束长度无法预先放 session_last；开始后没有正常 STOP/END 命令。停止供数会成为 underflow/fault，不是合法结束。对 RX 只写 STOP、对 TX 只停生产、超时后清理映射、反复 re-ARM 或巨量 count，均不能弥补这些契约。

## 4. 当前有限路径的生命周期边界

现有同步专用调用只支持声明总包数的完整会话；成功路径可概念映射为准备→预投递/ARM→运行→完成核对/排空→FLUSH→空闲。**本轮没有新增名为 Idle/Prepared/... 的可运行异步 session 对象**，避免给不完整能力套一个看似完整的状态机。

失败路径：停止继续提交，抛错并锁存本地 `_iq_fault`；不把超时数据交给用户，不重用未知槽。RX 尝试 CLOSE 时以内核 EBUSY 保留映射；TX 未知所有权时不 CLOSE。析构后 kernel 仍可能持有 orphan ring；重新打开并不证明恢复。应用必须停止使用并检查设备/驱动，不能自动 reset/reload/rescan。

`read` 等待超时、停止唤醒、并发 stop、stop deadline、运行 worker 析构安全等公共流语义目前**不支持、未验收**，不是由 callback 回压测试代替。callback 必须自行及时返回；同步有限 API 不能强制取消任意用户 callback。销毁仍在被其他线程调用的对象也不受支持。

## 5. 实际发现并修复的软件错误

RF idle 检查原来只在 RX/TX CSR version==1 时查询遗留状态，而板卡已是 v2；新对象本地 active=false 时可能漏检前一个会话的 busy/pending/error。旧测试也仅给 v1，未覆盖当前板卡。

新测试先在 v2 注入 busy 并观察预期失败（[红日志](stale-v2-red.log)），再修复为 v1/v2 均检查，拒绝 RX mailbox pending/running/fault、队列残留和错误；未知非零版本拒绝 RF 变更。错误在 RF/no-OS setter 之前返回 U230StateError，不推进配置代次/不改 RF。v0 仍保留现有旧镜像边界。本轮没有用实板运行中改 RF 来复现风险。

## 6. 已测试与未测试

- 新 lifecycle 测试：mask1/2/3、匹配/冲突 mode、RX/TX timeout/短完成/error 后不再提交或消费、不复用未知槽、阻塞/抛错的 RX callback 在返回前后不被重投；0 包有限 API 拒绝。它们使用真实 pump，外部 DMA 边界注入，不模拟物理 DMA 停止。
- 真实 factory/control/capability 链：同一 lease 的只读能力、未知 CSR、缺失 bank、AXI error 不吞、公共 streamer 拒绝、RF v1/v2 遗留 busy/pending/error 和未知 ABI 互锁。
- 既有 peripheral 回归：匹配第二方向加入/冲突拒绝，双向共享 mask/rate；本轮补了 RX fault→拒绝 TX / TX fault→拒绝 RX 的跨方向隔离。
- 既有驱动三项离线测试：真实用户库 CLOSE EBUSY 不 unmap、REAP timeout 保留映射、正常 complete/close；真实 slot 状态短完成/重复/stale tag。**不是内核硬件 cancellation 测试。**
- 新 ON/OFF 独立构建与完整 CTest，实板只读能力及前后安全检查，最终数量/命令/产物哈希见 [verification.json](verification.json)。首轮回压测试 fixture 将 RX SID 写成 TX SID=0，触发真实 codec 拒绝；已改 RX SID=0xa0，失败日志保留。另一次扩展测试编译缺少异常头/使用不存在的常量，已修正测试，无生产绕过。

## 7. 下一阶段必须单独确认的底层契约

此处为待审批设计要求，**不是已实施方案**：

1. 定义正常 RX/TX STOP/END 的采样边界、ACK 与实际完成区别、实际首末 tick、接受/播放样本计数和部分包策略。
2. 定义 per-direction DMA cancel/drain：停止接单，处理预投递和未开始请求，给每个 tag 返回恰好一次终态（完成/取消/部分有效长度），证明 PCIe 总线不再访问缓冲后才允许释放；不能只给用户态一个提前 ACK。
3. 定义取消期间的并发、late/underflow/overflow/fault、对端运行、无参考输入/定时等待等边界，以及有界超时后的隔离/恢复规则。
4. 若暂不支持任意尾样本，先发布明确的包对齐 EOB 限制；不能静默补零或截断。硬件/驱动能力可发现，版本协商未知 fail closed。
5. 之后另走“修改→仿真→现工程生成候选 bit→板测→用户确认提交”；本轮不执行。完成该门槛后再恢复 Task3 完整状态机及 Task4/5/6。
