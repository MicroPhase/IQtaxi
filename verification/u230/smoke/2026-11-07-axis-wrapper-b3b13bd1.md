# U230 纯 AXIS wrapper 新 bit 控制响应上板测试

日期：2026-11-07，Asia/Shanghai。

新镜像 BUILD_ID 为 `b3b13bd1`，主机 GET_INFO 与 LOCAL BUILD_ID 寄存器均读回该值。PCIe 端点 `0000:06:00.0`、`10ee:7024`，重新绑定 `v3pcie`，链路 Gen2 x4。

本轮重新构建 u230_ctrl_smoke，CTest 2/2 通过。使用现有 U230ControlDevice API，未修改 M300 后端或内核驱动。

```bash
export LD_LIBRARY_PATH=/tmp/iqtaxi-u230-control/src/driver:/tmp/iqtaxi-u230-control/src/core
/tmp/iqtaxi-u230-control/src/example/u230_ctrl_smoke --id 0 --self-test
/tmp/iqtaxi-u230-control/src/example/u230_ctrl_smoke --id 0 --peek 0x4
```

- 1101 次 scratch 自检、2202 次模式写入读回全部通过，scratch 恢复为 0。
- ch0 H2C、C2H 各完成 8834 次 DMA，errors 均为 0；IRQ 17668 次、overflow 0。
- PRODUCT=0x30333255、BUILD_ID=0xb3b13bd1、CAPABILITIES=3、STATUS=1、协议错误计数=0。
- ch1～3 未运行 DMA，最终四通道 16 个 DMA 控制寄存器均为 0，无设备使用进程，驱动引用计数 0。
- FPGA 重配置时段记录过可纠正 PCIe RxErr；追加 1000 次自检前后，AER RxErr 累计均为 3，无新增，nonfatal/fatal 均为 0。

完整镜像哈希、时序、测试日志、计数和复现脚本保存在 FPGA 工作树：
`/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P1/axis-wrapper-board/README.md`。

本次确认纯 AXIS 封装后的 ch0 控制／响应及 peek/poke 正常；短事务测试不构成 IQ、射频、硬件时间戳、长期稳定性或 61.44 MSPS 2R2T 验收。板卡保留本次新 bit，仅为易失配置，未写 Flash。
