# IQTAXI U230 文档索引

更新：2026-12-16。当前开发功能检查点为 `605a7bb`，位于
`codex/u230-windows`，同时包含 Linux 与 Windows 的 U230 工作。
GitHub 默认分支 `master` 仍是此前版本。

| 内容 | 文档 |
| --- | --- |
| 支持范围和限制 | [当前状态](U230_STATUS.md) |
| 定时连续收发、长测命令和 LTE 验收 | [LTE 检查点](U230_LTE_20261216.md) |
| 原生 Device 和 RX/TX 语义 | [设备 API](U230_DEVICE.md) |
| RF、设备时间与参考源 | [能力接口](U230_CAPABILITIES.md) |
| UHD 与 srsRAN 接口 | [UHD](U230_UHD.md) |
| SoapySDR / Gqrx | [SoapySDR](U230_SOAPYSDR.md) |
| GNU Radio 原生块 | [GNU Radio](U230_GNURADIO.md) |
| AD9361 初始化与 LVDS | [数字校验](u230/AD9361初始化与LVDS校验.md) |
| 底层 RF 诊断工具 | [RF 示例](U230_RF_STREAM.md) |
| Linux / Windows 图形控制台 | [Linux GUI](../src/example/u230/gui_demo/linux/README.md)、[Windows GUI](../src/example/u230/gui_demo/windows/README.md) |
| HDSDR | [ExtIO](../src/HDSDR/README.md) |

旧计划和设计草稿已从当前文档树移除；可用
`git show 605a7bb:docs/superpowers/<旧文件>` 追溯。
`verification/` 保留当时的结果、源码指纹及脚本，其中硬编码路径和文档哈希
属于旧提交快照，不是当前回归入口。第三方和其他设备的有效文档、许可证继续保留。
