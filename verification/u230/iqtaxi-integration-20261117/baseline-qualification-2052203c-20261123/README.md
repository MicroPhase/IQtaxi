# U230 `2052203c` 开发基线复核

2026-11-23（UTC+08:00）。**保留为已知可用的开发基线，不做产品发布签核。** 本轮不更换 bit、模块或系统库，不启用 RF TX。原 FPGA/PCIe 源为 `c3b65b7`；IQTAXI `a363adf` 只对应早期 RX 检查点，不代表实际运行的 GNU Radio/TX 库。归档产物检查与运行时身份分别记录，不以文件哈希代替 FPGA 配置回读。

| 检查 | 本轮结果 |
| --- | --- |
| 恢复归档与运行身份 | [检查点哈希](frozen-checkpoint.log) 18 项一致；[板上读回](preflight-board.log) `2052203c`，PCIe Gen2 ×4、`v3pcie D79C47961059634FF56A49B`、`sg_chunk_dw=1024`，[主机预检](preflight-host.log)。测试进程实际使用[系统库与绑定](runtime-paths.log)，运行库另有[哈希](loaded-runtime.sha256)。 |
| GNU Radio 实板静音双工 | [60.007 s，2R2T @ 61.44 MS/s](duplex-60s.log)，RX 61.4393 MS/s/通道、间断 0，运行中写入两路 RX 增益成功。每通道 TX 主机接收与 FPGA 播放均为 3,688,991,670 样本，脚本确认两路 GNU Radio 端口计数；RX 使用实际路径，DAC 保持零源。见[命令](hw-command.txt)、[退出码](duplex-60s.rc)和[结束读回](postflight-board.log)。 |
| 驱动环结算 | [内核日志](duplex-kernel.log)中 TX `submitted=completed=28258`、`errors=0`；RX `submitted=completed=28255`、`errors=14`。RX 聚合计数也包含带错误码的停止取消终态，本轮没有逐项状态记录，不能证明 14 项都属于预期取消，也不能把它们直接计为数据丢失。 |
| 软件回归 | [本轮 CTest](ctest.log) 21/22；`u230_grc_examples` 在 `u230_gui_2r2t_simple.grc` 的 `Muted` 合同断言处失败，工作树当前保存 `RF`。只对[临时副本](grc-control.diff)改变该值后，原测试[完整通过](grc-control.log)。未修改工作区或安装流图。 |

## 作为产品平台还缺什么

- **可恢复、可重复：** 固定发布组合并校验工作树/安装包差异；分离默认静音的交付模板和用户 RF 配置。隔离 DMA 分配失败、应用 RX 溢出、历史 TX 欠载，分别保留首错和环结算证据；补真实 TX 结算超时后同代次所有权与恢复。完成 1/10/60 分钟、空闲及固定主机压力、并发控制、冷启动、重枚举和回滚。参考 [Task 7](https://github.com/MicroPhase/IQtaxi/blob/605a7bbae6ca8407ffd9cb1ef6b8453f441a49b2/docs/superpowers/plans/2026-11-17-u230-iqtaxi-integration.md)。
- **稳定的 SDR 应用接口：** 保持 GNU Radio 原生 IQTAXI 和 Soapy/Gqrx；明确增益/衰减在线更新、LO 和采样率当前重开流、RX 带宽启动配置的边界。定义并验收通用流定时、首样本/缺口元数据、任意 N 样本与错误可恢复性。B210 类体验不等于能直接加载 UHD；仅在确有 UHD 应用需求时单列兼容工作。
- **硬件和射频：** 补齐 STA/CDC/I/O、受控有线 RF 台架上的两通道指标及相位/延迟重复性，验证外部参考与真实双板同步。通过静音 TX 播放不代表真实 RF 发射已验收。B210 作为双通道 AD9361、完整主机 API、外部参考与可复现实测的参考，不作为 U230 的采样率或接口承诺。官方依据：Ettus B210 产品页 `https://www.ettus.com/all-products/ub210-kit/` 与 UHD B2xx 手册 `https://files.ettus.com/manual/page_usrp_b200.html`。手册的 30.72 MHz 是 B2xx 双通道主时钟规格，不能用它与本轮 U230 数据直接宣称产品整体性能超越 B210。

本轮未做 10/60 分钟压力、真实 TX DMA 超时、板卡掉电/重枚举、双板或 RF 指标验收。用 `sha256sum -c artifacts.sha256` 核对本目录证据副本；`test-inputs.sha256` 对应复测时的 IQTAXI 工作区文件。

## Git 开发检查点复核

在独立目录导出 Git 暂存区并从源码构建。Linux Release 启用 U230、GNU Radio 和 SoapySDR 的 [22 项 CTest](checkpoint-ctest-on.log)全部通过。关闭这三个组件的兼容构建通过 [13 项 CTest](checkpoint-ctest-off.log)。提交中的 1R1T 和简洁 2R2T 样例保持 TX Muted。已有工作区 RF 参数保存在本地流图。
