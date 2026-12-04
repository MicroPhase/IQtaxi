# U230 GUI Windows 移植边界

当前只实现 Linux。Windows 版沿用 `../common/` 的 2R2T、置零、FFT 与诊断规则，以及 `../third_party/imgui/` 的 UI 依赖。仍应通过 IQTAXI 公共 U230 能力和流接口；不能在 GUI 内另写 PCIe 路径，也不能用已提交样本计数代替 FPGA 播放报告或 RF 观测。后续加入 Windows 构建入口之前，先确认对应 IQTAXI Windows 分支提供同等的 RF 控制、双工、有限等待及 STOP 结算接口。
