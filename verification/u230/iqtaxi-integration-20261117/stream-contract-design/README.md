# STOP/突发/多设备同步：架构设计与既有基线验证

日期2026-11-17。**这是设计检查点，不是新功能实现/验收。** 当前Task3安全门及插件暂停状态未变。没有新增RTL、API或驱动代码，没有访问板卡/配置RF/安装库/重建或下载bit，没有提交。现有脏改动完整保留。

- [架构设计](https://github.com/MicroPhase/IQtaxi/blob/605a7bbae6ca8407ffd9cb1ef6b8453f441a49b2/docs/superpowers/specs/2026-11-17-u230-stream-stop-burst-sync-design.md)
- [工作树/保护产物基线](before.json)：两仓库868个源码/文档文件及261个旧证据/候选bit/已安装module/既有仿真产物的SHA；git diff与status独立归档。
- [既有仿真输出重定向说明](simulation-adaptation.json)、[实际运行副本](run-existing-sim.sh)：只固定原root并改输出目录，原脚本/测试/RTL未修改。未覆盖旧build/sim。
- [仿真结果](sim-results.json)：定时RX四复位相位，另mailbox、time_control、RX-only time_control、DMA lifecycle/drain各一次，共9次成功；原始日志位于本目录。
- [设计自审](review.md)、[最终保护/范围检查](verification.json)。

## 验证范围

既有timed RX测试同时检查mask1/2/3的真实payload源索引和first_tick，含早ACK、armed STOP、late、进位和缺失目标样本。其余用例检查现有时间/邮件箱和原DMA生命周期。不验证尚未实现的CANCEL_ALL、HW_QUIESCENT、精确任意N、扩展尾包或group协调。

仿真有timescale继承/部分i_ref_clk悬空等警告，完整保留；这些通过结果不能代替真实transport取消、STA/CDC或物理多板同步验收。

复现命令（在本目录运行）：

```bash
for phase in 0 1 2 3; do
  bash ./run-existing-sim.sh u230_timed_rx_tb +RESET_PHASE="$phase"
done
for test in u230_timed_rx_mailbox_tb u230_time_control_tb u230_time_control_rx_only_tb u230_iq_dma_lifecycle_tb u230_iq_dma_drain_tb; do
  bash ./run-existing-sim.sh "$test"
done
```

## 参考资料获取边界

[reference-fetch.json](reference-fetch.json)记录官方Linux6.8 device-io和MSI文档的URL/hash，HTML和纯文本原文各自保留。它们支持driver有序PIO读结算的设计依据，不能证明当前RTL已经实现这个顺序。

本地UHD `host/docs/sync.dox` 与 `host/examples/rx_multi_samples.cpp` 已读取并快照，[来源/hash](local-references.json)。官方在线同步手册HTTP403，保留失败，不报告在线阅读成功；实际参考本地源码文档。

## 后续

书面设计获确认后再编写A阶段实施计划并做失败测试。先STOP/取消/安全释放，后任意尾样本和共同未来T协调。不能因为已有单板定时RX回归通过，就宣布真实多设备同步或新停止能力可用。沿用当前工程/约束，不自动提交。

校验器首轮因先查链接、后生成sim-results/verification两个自引用产物，报两个缺文件；保留[初轮报告](verification-initial.json)。已调整为先写仿真汇总，再查链接，并只豁免本次即将写出的verification自链接。该失败是证据生成顺序问题，不是仿真或功能失败；最终报告重新运行生成。
