# U230 IQTAXI 诊断台 · Windows

Windows 版使用 Win32 和 Direct3D 11，与 Linux 共享界面、IQTAXI 会话、双通道信号源和频谱处理。实板连续流使用 Windows ANT PCIe 测试驱动 `0.1.15.0` 或更新版本，以及支持 RX 包边界 STOP 和有序 TX EOB 的 U230 固件。安装驱动后在设备管理器确认 U230 已启动。

在 Visual Studio x64 开发终端从 IQTaxi 根目录构建。将最后一个参数替换为本机 `ant_pcie/driver/windows` 的绝对路径。

```powershell
cmake -S . -B build-u230-gui -A x64 -DENABLE_WIN=ON -DENABLE_U230_PCIE=ON -DENABLE_U230_GUI_DEMO=ON -DANT_PCIE_WINDOWS_INCLUDE_DIR=D:/ant_pcie/driver/windows
cmake --build build-u230-gui --config Release --target u230_gui_demo
```

程序在 `build-u230-gui/src/example/u230/gui_demo/Release/u230_gui_demo.exe`。普通权限可运行 `--mock`，实板控制需从管理员终端运行。连接后可分别启停 RX 和 TX，设置 RX/TX 频率、增益、幅度与每路基带单音，在 Measurements 查看双 RX 频谱、波形和 TX 停止后的实际播放报告。

- `--hardware-rx-smoke` 运行 15.36 MS/s 的双 RX，验证接收连续性及包对齐停止。
- `--hardware-smoke` 运行 15.36 MS/s 的双 RX 与静音 TX，验证 GUI 到实板的样本交付与正常停止。
- `--hardware-smoke-61m` 运行相同的 61.44 MS/s 测试。
- `--hardware-restart-61m` 在同一个 RX 会话中运行两轮约 3 秒的 61.44 MS/s 静音 TX，核对每轮正常停止和 TX 样本计数。
- `--bench-tx1`、`--bench-tx2` 在已接好衰减回接的屏蔽台架上逐路发射。固定 2R2T、61.44 MS/s、A 端口、RX/TX LO 1.850 GHz、选中路 60 dB 衰减及 +960 kHz 基带。实际射频判定单独输出。

Windows 已接入 RX/TX 环、RX 短尾和 TX EOB 停止结算接口，以及支持 `RECOVER_RX` 固件的 RX 故障恢复。实板已验证 61.44 MS/s 2R2T 静音双工、TX 停止与同会话重启。屏蔽台架两路射频单音的接收检测仍待通过。Flash 操作尚未接入。

RX 出错后，GUI 保留首次错误。显示 `RX is ready to restart` 时可点 `Start RX`。无法确认 DMA 和设备状态时，GUI 释放连接。再次点 `Connect U230` 时会尝试恢复固件遗留的 RX 局部故障。

GUI 运行期间会关闭 Windows 控制台的 QuickEdit 快速编辑，避免鼠标选中文字时暂停写入日志。旧版若停在 `Applying RF settings...`，且控制台标题显示“选择”，可在控制台按 `Esc` 退出选择。
