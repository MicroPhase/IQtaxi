# U230 当前支持状态

更新：2026-12-16。当前开发分支 `codex/u230-windows`，功能检查点 `605a7bb`。
名称保留自 Windows 移植阶段，分支同时包含 Linux 原生流和 LTE 定时流修复。
默认分支 `master` 未包含本检查点。[文档索引](README.md)

- 公共 Device 提供 RX/TX 和 RF/时间控制；原生 IQTAXI 实现定时连续 TX、
  任意长度分片组包、尾包补零及 STOP 硬件播放校验。
- UHD 调用 IQTAXI 的时间和流接口；srsRAN 使用 RX 驱动 TX 固定 +4 ms。
- SoapySDR、GNU Radio、Linux/Windows GUI 和 HDSDR 各有独立封装及验收边界。
  原生新增能力不能自动等同于每个插件都开放该能力。
- 当前配套 FPGA 为 `42415202`，源检查点 `817a91f`。原生/CPU 压力/
  静音 eNB 六个场景完成 30 分钟，另有 20 轮定时启停。Linux 原生及 UHD
  配置离线 CTest 为 19/19。
- 屏蔽环境 U230 eNB、U220 UE 和 EPC 完成接入，双向 ping 各 100/100，
  每方向 128 kbit/s 双向 UDP 完成 1801 秒，无掉线；上行无丢包，
  下行报告丢 8/56282，另有 1 包在统计截止时未核对。

完整计数、构建、库路径、接口 ABI 注意事项及 srsRAN 外部依赖见
[定时流与 LTE 检查点](U230_LTE_20261216.md)。
FPGA 仍有负 setup slack 和 18 项 CDC Critical；高吞吐、TCP 长稳、
失步恢复和反复接入尚未验收。当前为开发功能基线，不是完整发布签核。
