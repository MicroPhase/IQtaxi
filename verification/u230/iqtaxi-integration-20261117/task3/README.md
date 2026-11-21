# Task3 检查点：能力审计、有限流防回归及 RF v2 互锁

2026-11-17。**审计已完成，但 Task3 完整公共生命周期未通过，Task4/5/6 暂停。** 不能把本次测试通过解释为已经支持开放式流或安全取消。

## 已交付

- 同一 U230 控制会话的只读 `getStreamCapabilities()`，原始 CSR version/feature 与有限/定时/mask2 前提，以及明确关闭的 DMA cancel、有界 stop、连续应用流、任意尾样本和公共 streamer 能力。
- 真实 finite pump 的 mask1/2/3 timeout/短完成/error 所有权、callback 回压/失败不重投测试；真实 factory/control 后端查询/错误处理，以及两方向 fault 互相隔离回归。
- RF idle 原实现只查 CSR v1，漏掉当前 v2。新增失败用例后修复 v1/v2、RX mailbox pending/running/fault、未知非零 ABI 互锁，RF setter 前拒绝。
- 更新计划/规格/用法/两仓库状态，保留旧 Task1/2 构建和证据，不自动提交。

## 不交付及阻塞项

[完整能力审计](capability-audit.md)列出源码、RX STOP 后预投递 DMA 不足长度的反例、TX 无正常 STOP 的证据。ring 无 CANCEL，REAP timeout 不转移所有权，CLOSE inflight 返回 EBUSY。完整 Idle/Prepared/... 异步 session、stop 唤醒、并发 stop、运行中销毁和 arbitrary EOB 没有实现或验收；不能用 callback、析构、重开、超大 count 或重复 ARM 绕过。

## 验证入口和结果

最终可复现记录：[verification.json](verification.json)，入口 [verify-final.py](verify-final.py)。它验证新 ON/OFF 构建（16/11项CTest）、两项新增/扩展用例各重复10次、严格编译、既有驱动三项离线测试、M300发现回归、OFF无v3pcie依赖及符号、匹配构建库路径、实板只读查询与前后安全状态、历史证据/产物/两仓库输入保护。结果以该JSON中的`passed`为准，不以本文预写测试数字代替执行。

新构建：`build/u230-task3` / `build/u230-task3-disabled`。未替换系统库、旧build或插件。旧Device/DataStream头不变；可选能力接口新增方法，必须头文件/库匹配。

实板保持原2052201e，RX v2/0x3e03、TX v2/0x1f；只读factory/control/API查询，不初始化RF、不执行IQ DMA、STOP、FLUSH、set-time、source切换、JTAG或RF发射。前后应为空闲、无pending/error、DAC zero/最大衰减、BIST/loopback关闭、Internal/Disabled参考，详细输出在安全日志。没有实板制造 orphan DMA 或执行取消测试；当前门槛明确不满足。

## 红绿及中间失败记录

- `lifecycle-red.log`：新能力解码头尚未实现，预期编译失败。
- `capability-red.log`：公共可选接口尚无getStreamCapabilities，预期编译失败。
- `stale-v2-red.log`：实际RF idle漏洞，v2 busy仍可设置；修复后的`stale-v2-green.log`及最终回归。
- `lifecycle-green.log`、`first-ctest-on.log`保留第一次fixture错误：RX SID用0（TX值），codec拒绝后没进入callback；后改为正确0xa0，不改生产codec/所有权逻辑。文件名是当时执行阶段，不表示该次通过。
- `build-on-progress.log`保留新增错误处理测试缺异常头/使用不存在常量的编译错误；修正后有后续完整日志。
- `host-before.patch`、`fpga-before.patch`、`before.json`是本任务开始时含既有dirty work的输入，未reset/stash/回退；`final-inputs.json`记录最终源码/文档哈希。

本轮无提交、tag、merge或push。下一步需要用户确认独立的 FPGA/驱动 STOP/取消/尾包契约工作，当前不擅自修改底层。
