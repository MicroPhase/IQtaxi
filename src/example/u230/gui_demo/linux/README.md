# U230 IQTAXI 2R2T 射频控制台（Linux）

默认双通道 RX/TX，直接使用 IQTAXI 的 Device 和 streamer 接口。启动时射频 TX 关闭；单路测试信号可以置零。

## 启动

在 IQTAXI 仓库根目录执行：

```bash
./src/example/u230/gui_demo/linux/run.sh
```

点 **Connect U230**，等待初始化完成，再点 **Start RX**。程序不需要 sudo。先退出占用同一设备的 Gqrx、GNU Radio 和其他测试程序。

`run.sh` 会使用当前验证过的构建（若本机有 `build/u230-gui-demo/verified-build-directory.txt`），否则使用 `build/u230-gui-demo`；启动时打印实际可执行文件路径，并避开 `LD_LIBRARY_PATH` 中的旧版 IQTAXI。模拟运行加 `--mock`：

```bash
./src/example/u230/gui_demo/linux/run.sh --mock
```

## 从源码编译

需要现有 IQTAXI Linux 构建环境、GLFW/OpenGL 和 `ant_pcie` 驱动及用户库。本目录包含 Dear ImGui 源码及许可，无需 UHD、GNU Radio 或 SoapySDR。仓库其他 GUI 示例还需要 GLEW。

```bash
cmake -S . -B build/u230-gui-demo -DENABLE_U230_GUI_DEMO=ON
cmake --build build/u230-gui-demo --target u230_gui_demo -j
U230_GUI_BUILD_DIR="$PWD/build/u230-gui-demo" ./src/example/u230/gui_demo/linux/run.sh
```

如果 ant_pcie 用户库尚未安装，在 CMake 配置时加 `-DANT_PCIE_INCLUDE_DIR=… -DANT_PCIE_LIBRARY=…`。GUI 是可选构建，不更改系统安装。

## 在线调参

所有数值框按 **Enter** 或结束编辑（Tab/点击其他控件）即提交；按 **Escape** 取消编辑。连接后框中显示硬件读回值，失败时显示错误。输入单位为 MHz、MS/s、kHz 和 dB；TX 衰减按 0.25 dB 步进取整。

| 控件 | 运行时行为 |
| --- | --- |
| RX/TX 中心频率 | 使用 IQTAXI 在线调频。同一增益频段且无需 TX 校准时不重启；跨增益频段或需要校准时由 IQTAXI 自动结算、恢复。顶部提示实际路径。 |
| RX1/RX2 增益、TX1/TX2 衰减 | Channel 1 / Channel 2 独立设置，通过专用在线接口下发，不重启流。RX 增益范围取决于当前 LO 频段。 |
| 公共采样率、RX/TX 带宽 | 可在收发时修改。示例先结算 TX、停止 RX，再配置并按原状态恢复；有真实短暂中断，不保证样本连续。TX 信号发生器、FFT 坐标和时域刻度随读回值更新。 |
| RX/TX 端口 | TX 停止时可修改；正在接收时自动结算、重开 RX。 |
| Test tone enabled | 取消时仅把对应 TX 通道后续生成的 I/Q 置零，不重启另一通道，也不关闭 RF 输出；已排队的样本仍正常播完。 |
| Tone offset / amplitude | 单通道设置，保留另一路；偏移必须在当前 Nyquist 范围，幅度为 0..1 FS。 |

默认 15.36 MS/s、RX/TX LO 2400 MHz、12 MHz 带宽、RF A、RX 各 20 dB、TX 各 60 dB 衰减，测试信号分别为 +960 / -960 kHz、0.15 FS。RX 与 TX 各自的 LO、带宽由其两个物理通道共享，不能独立设置两路 RX 的 LO。

## 测量与停止

- **RX spectrum**：两路 4096 点 Hann FFT，带 MHz/dBFS 坐标、预期 TX 频点和邻近峰值。采样率/接收频率/增益等变化后自动废弃不匹配的 TX-off 基准。`dBFS` 和噪底未校准为 dBm。
- **RX time domain**：两路 I/Q 波形。
- **TX baseband**：软件实际提交的基带预览，不能证明射频口有输出。
- **Diagnostics**：RX 交付数、间断指示、等待计数、TX 主机接受数、STOP 后验证的 FPGA 累计播放量，以及最后一次结算段的 tick。跨重配的 tick 不拼成一段连续时间。

**Start RF TX** 会请求确认，若 RX 尚未开始，也会启动 RX。应在有合适衰减和端接的同轴回接、频谱仪或屏蔽测试环境下验证发射。不要将 TX 直接连接 RX。**Stop TX** 结算播放并关闭射频 TX；**Disconnect** 和正常关闭窗口均会结算并释放设备。全局 RF TX 路由的开关会短暂结算并重开接收。

## 回归验证

```bash
cmake --build build/u230-gui-demo --target u230_gui_demo u230_gui_signal_test u230_gui_session_test -j
ctest --test-dir build/u230-gui-demo -R '^u230_gui_' --output-on-failure
```

自动 CTest 不访问板卡；安装 `xvfb-run` 和 `xauth` 后会额外运行窗口冒烟测试。独占板卡时可手动运行 `u230_gui_session_test --board-muted`，它在射频 TX 关闭下检查双工、逐通道置零、在线调频和增益/衰减、采样率/带宽重配、跨频段校准及累计播放量。
