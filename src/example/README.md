# IQTAXI 示例目录

示例程序按设备和用途分目录组织：

| 目录 | 内容 |
| --- | --- |
| `e100/` | E100 控制、收发、录制、回放和 GUI 示例 |
| `e200/` | E200 IQ 收发、双通道 RX、录制和回放示例 |
| `e206/` | E206 IQ 收发和录制示例 |
| `m300/` | M300 PCIe/XDMA、AD9361、RX/TX probe 示例 |
| `u230/` | U230 自定义 PCIe 控制通道 peek/poke 冒烟工具 |
| `tools/` | 跨设备工具，例如固件更新 GUI |
| `third_party/` | 示例 GUI 使用的第三方源码 |

构建出来的可执行文件名保持不变，例如：

```bash
cmake --build build --target m300_rx_iq_probe m300_tx_iq_probe
```

M300 当前原生 IQTAXI 主线是 RX-first：

- `m300_iqtaxi_rx_example` 展示最终交付 API 风格，只使用公共 `Device` 和 `rx_streamer` 接口。
- RX 通过 `M300_XDMA` 和 `/dev/xdma0_c2h_1` 接入。
- 控制面通过 `/dev/xdma0_h2c_0` 和 `/dev/xdma0_c2h_0` 接入。
- TX probe 可用于 FPGA bring-up，但正式 `m300_tx_streamer` 还未接入统一 IQTAXI API。

U230 当前只接入独立的控制型 API，不注册为已支持 IQ streaming 的完整 `Device`：

```bash
cmake -S . -B build-u230 -DENABLE_U230_PCIE=ON
cmake --build build-u230 --target u230_ctrl_smoke
build-u230/src/example/u230_ctrl_smoke --id 0 --self-test
build-u230/src/example/u230_ctrl_smoke --id 0 --peek 0x4
build-u230/src/example/u230_ctrl_smoke --id 0 --poke 0x10 0xa55a1234
```

此 backend 使用系统 `libant_pcie` 的 Block DMA channel 0。每条控制命令严格按 H2C 32B 完成后再请求 C2H 32B 响应。写操作客户端只允许 documented RW scratch 地址 `0x10`；`--self-test` 会保存并恢复 scratch 初值。U230 IQ、RF 初始化和时间戳接口仍未开放。

M300 在线烧录地址 0 的单一启动镜像，并回读校验：

```bash
# 在 xilinx_image_builder 仓库根目录执行；默认会要求输入 PROGRAM 确认。
/path/to/IQtaxi/build/src/example/m300_flash_update \
  --bin hdl/m300/vivado/project/m300_golden/m300_golden.runs/impl_1/system_top.bin \
  --base /dev/xdma0
```

文件长度无需预先对齐，程序会在内存中以 `0xFF` 补齐到 4 KiB 后进行
XDMA 传输，固定从 Flash `0x00000000` 开始擦写。写完后通过
`/dev/xdma0_c2h_1` 回读输入文件的原始长度，默认保存为
`system_top.bin.readback.bin`，并逐字节校验；只有校验成功才从地址 0
重载。可用 `--readback PATH` 指定回读文件，自动化调用可加 `--yes`，调试
时可加 `--no-reboot`。如果镜像已经写入，只需回读现有 Flash，可加
`--verify-only`；该模式不会擦除、写入或重启。单镜像没有掉电回退，擦写
期间不要断电。
