# Task2：公共 RF / 设备时间 / PPS / 参考能力

日期：2026-11-17。源码保持未提交；原 FPGA 2052201e、驱动与系统库未替换。只扩展上位机公共控制层；通用 streamer / SoapySDR / GNU Radio / UHD 未交付。

## 输入与范围

- `before.json` / `before.patch`：本任务开始时两个仓库 HEAD/分支/dirty 输入哈希与主机差异；保留 Task1 和更早未提交工作。
- 主机：`/home/wcc/mp_demo/custom_api/MICROPHASE_IQ_TAXI`，`codex/u230-iq-stream`，HEAD `97c961ed48a89b9ca9169f342cd4157d2290c786`。
- FPGA：`/home/wcc/wcc_demo/pcie_worktrees/u230-sdr`，`codex/u230-sdr`，HEAD `d221881db973cfbc601739271c9c7c080c8e74cf`；本任务仅更新两份状态/路线文档。
- 工厂构造仍仅 GET_INFO，不初始化射频；新的侧接口复用唯一 U230ControlDevice / 租约 / phy。不改变 Device/DataStream 头和旧虚表。
- [API、错误及单位契约](../../../../docs/U230_CAPABILITIES.md)。配置代次与 rate-valid 区分；等待取消不取消硬件；主机会话 request_id 防止 cancel→同tick rearm 的旧 token 别名。

## 红绿证据

- `capability-red.log` / `time-red.log`：真实工厂还没有侧接口时，新增断言失败。
- `time-green.log`：时间/参考委托、64位冻结快照、无PPS、armed、超时/取消通过。
- `rf-red.log`：RF尚未实现，initializeRf明确拒绝。
- `muted-atten-red.log` / `muted-atten-green.log`：编程attenuation不应隐式启用DMA，也不能静默忽略参数；最终DAC zero和衰减可独立配置。
- `getter-fault-red.log`：RF getter检测共享rate读回失败后，旧time-rate仍有效；最终实现已使RF not-ready、time-rate失效并尽力静音。
- `mute-context-red.log`：读回失败展开作用域后，故障静音曾丢失no-OS活动上下文；补充上下文检查的fake证明后，恢复同一phy上下文再静音。
- `strict-existing-indentation.log`：严格编译发现既有PN打印单行for的误导缩进，仅拆行修正，无逻辑改动。
- `rearm-red.log` / `rearm-green.log`：取消后同tick重armed曾可被旧硬件token误认；增加主机会话ticket后拒绝旧plan，无硬件ABI改动。
- `rf-progress*.log`、`more-tests*.log`保留中间结果，包括测试边界误把写echo替换成PN状态、以及忽略模拟自由运行时间/显式设时顺序的断言问题；修正测试模型/断言后重跑，不作为最终通过证据。
- 最终命令/退出码/日志、输入和二进制哈希以 `verification.json`、`final-inputs.json` 和 `verify-final.py` 为准。脚本只验证当前Task2，不重写Task1档案。

## 离线验证

新 `u230_device_capabilities_test` 使用真实 Device 工厂、控制协议/独占租约、控制器和RF路径，替换外部v3pcie及no-OS API边界。测试内no-OS模型**不是模拟器或模拟RF/校准模型**；既有no-OS平台/初始化失败/上下文测试继续回归。

覆盖共享LO/rate、独立gain/attenuation、signed/分数单位、参数边界、硬件残留active/pending/error、armed互锁、原子tick、代次、应用/取消、等待锁释放、setter/读回失败静音与隔离。Linux ON15/OFF10项CTest；旧M300 discovery协议冒烟。OFF DSO无libv3pcie依赖或fpga_*未解析符号。

构建在 `build/u230-task2` / `build/u230-task2-disabled`。运行显式设置这两目录各自的driver/core LD_LIBRARY_PATH，防止误载系统旧同SONAME库。既有build与安装库不被覆盖。

## 实板（无 IQ DMA，无 RF 发射使能）

`board-capabilities.cpp` 通过新公共接口测试；最初执行记录 `board-capabilities.log`，后加带宽和tick斜率粗检查的记录 `board-final.log`；最终验证脚本重新编译执行，见 `final-board-capabilities.log`。

- GET_INFO/能力、无外部10MHz发布、初始source/status；显式AD9361初始化和四分量RX/TX PN正/负校验。
- 初始真实RF gain读回71/71（不是伪造默认20）；显式设置20/25。
- RX LO2.3 GHz、TX LO2.5 GHz的共享通道读回；bandwidth20 MHz应用报告。
- 61.44→30.72→61.44 MSPS；配置代次推进、旧time-rate无效，显式setTimeNow重新建立有效上下文。
- 30.72M raw tick对主机200ms单次粗检查约30.70M tick/s（10%容差），仅排除单位/倍率错误，**不是晶振精度、GPS/PPS驯服或长期同步验证**。
- 收尾恢复61.44M/2.4GHz/56MHz、gain20/20、DAC四路zero/89750mdB；BIST/loopback关闭，RX/TX idle/pending0/error0，reference Internal/Disabled、time Disabled、DAC raw16=42580。
- `final-safe-before.log` / `final-safe-after.log` 和 fuser/ldd 记录核对当前身份、状态及实际库。

未重测6分钟GPS驯服，未进行IQ样本传输、RF空口、频段/全部采样率遍历、Windows/插件构建。原设计4个setup违例仍是既有限制；本任务不更改或扩大FPGA签核结论。

## 下一检查点

Task3：核实硬件表达的停止/排空/取消和DMA所有权，再实现流生命周期。不能用超大包数或循环重新ARM冒充开放式无缝连续流。提交仍须用户明确确认，测试通过不是提交授权。
