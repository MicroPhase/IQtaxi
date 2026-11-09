# U230 AD9361 初始化／LVDS 验收记录

日期：2026-11-09。当前验收范围仅为主机自定义 PCIe ch0 控制、SPI／AXI 外设访问、AD9361 2R2T LVDS DDR 初始化和 AXI_AD9361 内部 PN 检查。

## 主机实现

公开入口为 `U230ControlDevice::initializeAd9361()`，独立参数和报告位于 `include/sdr/api/U230Ad9361.hpp`。命令行工具为 `/tmp/iqtaxi-u230-init/src/example/u230_ad9361_init`。共享 no-OS C 回调通过线程局部上下文分派；U230 平台、默认参数和控制器独立，M300 保留其传输实现。`host-source-manifest.json` 保存本次源文件与二进制 SHA256。

```bash
export LD_LIBRARY_PATH=/tmp/iqtaxi-u230-init/src/driver:/tmp/iqtaxi-u230-init/src/core:/usr/local/lib
/tmp/iqtaxi-u230-init/src/example/u230_ad9361_init --run --rate 61440000 --observe-ms 10000 --repeat 3
```

此命令需要板卡运行已验收的观察镜像；不能用于规避普通镜像的控制错误。

## 验证文件

| 文件 | 结果与范围 |
| --- | --- |
| `build-final.log`, `ctest-final.log` | 完整主机构建、6 项 CTest 通过 |
| `build-disabled-final.log`, `disabled-context-test.log` | 关闭 U230 的 M300 probe 构建与通用上下文测试通过；未做 M300 实板测试 |
| `m300-discovery-final.log` | M300 discovery 协议测试通过 |
| `board-init-negative-soak.log` | 3 次完整初始化，RX/TX 各 61.44 MSPS；每方向每次 10 秒，四分量 PN 全 0；负向检查均为 `0x2` |
| `restored-state.log` | 独立读回：BIST／数字回环关闭，DAC 零源，protocol_errors=0 |
| `board-old-spi-preflight.log` | SPI mode 0 旧镜像 ID 错误时按预期拒绝初始化 |
| `negative-unsupported-selection.log` | 早期无效负向选择记录；最终已改为实际 BIST/custom 检查路径切换 |

## 镜像限制

通过镜像为 FPGA 工作树的 `fpga/u230/build/ad9361_control_ila_20261109/control_ila.bit`，SHA256 为 `0deeb771b98e7e0d027d1aaec480aaa64f624517280314d5de11eba8915ce791`。该镜像与失败普通实现的 BUILD_ID 均为 `784d4a0d`，必须按路径／SHA 区分。

失败普通实现及保留原布局的诊断实现仍复现控制数据 bit74 异常。有效 Completion 捕获显示输入 bit74=0，而 DMA 用户输出 bit74=1，异常发生于 FPGA 内部。尚未定位根因，重新布局后的通过结果不能作为普通实现已经修复的依据。

完整 FPGA 构建、配置、时序、ILA 与镜像摘要见 `/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/verification/u230/evidence/P2B/ad9361-init-board/README.md`。完整时序签核仍未完成，主机 IQ、硬件时间戳、射频性能与零丢样吞吐尚未验证。
