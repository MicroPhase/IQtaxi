# U230 AD9361 初始化与 LVDS 数字校验

本入口用于当前初始化专用 FPGA 镜像。AD9361 固定 2R2T LVDS；主机只使用 ch0 控制/响应，不启动 IQ DMA。RX0/TX0 的主机 IQ 业务以及时间戳留待后续阶段。

## 构建与调用

```bash
cmake -S . -B /tmp/iqtaxi-u230-init -DENABLE_U230_PCIE=ON
cmake --build /tmp/iqtaxi-u230-init --target u230_ad9361_init -j6
export LD_LIBRARY_PATH=/tmp/iqtaxi-u230-init/src/driver:/tmp/iqtaxi-u230-init/src/core:/usr/local/lib
/tmp/iqtaxi-u230-init/src/example/u230_ad9361_init --help
/tmp/iqtaxi-u230-init/src/example/u230_ad9361_init --run --rate 61440000 --observe-ms 1000 --repeat 3
```

明确提供 `--run` 后才执行初始化。默认参考时钟 40 MHz、RX/TX LO 2.4 GHz、模拟带宽 56 MHz。采样率必须在 FIR bypass 当前支持的 2,083,334～61,440,000 Hz 范围；超限参数报错，不截断。CLI 的 `--reference` 必须与实际板级参考时钟一致。默认不开启 FIR 滤波器，仅装载参考系数。DAC 选择零数据源，TX1/TX2 衰减均为 89.75 dB。

公共 API：

```cpp
#include <sdr/api/U230ControlDevice.hpp>
sdr::api::U230ControlDevice device(0);
sdr::api::U230Ad9361Options options;
auto report = device.initializeAd9361(options);
```

`initializeAd9361()` 对整次操作持有设备事务锁。原始 SPI/AXI API 的其他线程调用会等待；另一个进程无法同时打开同一设备的 U230 控制会话。设备对象必须覆盖整个初始化/使用期间，不应与其他程序绕过 U230 API 直接争用 DMA 或寄存器。

## 初始化与验收顺序

1. 检查板级电源配置、参考时钟锁定、RESETB 保持完成和故障位；释放 RESETB，核对 AD9361 产品 ID 及 RX/TX AXI core 版本。
2. 使用独立 U230 默认参数调用共享 ADI `ad9361_init`。U230 GPIO/SPI/AXI 回调通过自定义 PCIe 控制协议，不打开 XDMA。
3. 初始化四分量 ADC/DAC，选择 DAC 零源；设置采样率、带宽，并保存完整 RX/TX 时钟链。
4. 调用 ADI 数字调谐：扫描 25、40、61.44 MSPS 的 RX PRBS/PN，再扫描 TX 内部 PN 和 AD9361 数字回环。日志保存每个扫描点的通过窗口和最终延时。使用非零最高扫描频率，保留 ADI 的失败返回；不能使用会将调谐失败清零的 current-rate-only 分支冒充通过。
5. 恢复请求采样率对应的完整时钟链，检查 RX/TX 实际采样率、RFPLL、core reset/status。
6. 在最终采样率下分别观测 RX 和 TX 四个分量 I0/Q0/I1/Q1 的粘滞 PN 状态。先逐个切换到错误 PN 序列，要求每个分量都能检出 PN_ERR/PN_OOS；恢复正确选择并清除初始状态后，整个观察期间只读并累计，PN_ERR/PN_OOS 必须为零；每种方向默认至少观察 1 秒。观察期间不发送主机 IQ。
7. 恢复 PN 测试前的 BIST/回环、ADC 控制和 PN 选择、DAC 数据源和 IQ 校正；再次检查 ready，才输出 `PASS_U230_AD9361_INIT`。

每次 `initializeAd9361()` 都重新执行初始化，可用 `--repeat` 验证重复性。发生异常时报告具体阶段并清理控制器状态；已发生传输/协议错误的设备会话不会自动重试写请求。恢复失败会单独报告，不能据此认为硬件配置已经恢复。

## 共享实现与 M300 兼容

`src/driver/ad9361/noos_platform.*` 是唯一 no-OS 全局 C 回调分派器，使用线程局部活动上下文和嵌套 RAII scope。M300 保留原 SPI burst/trace 和 XDMA 实现。U230 的平台实现、默认参数副本、初始化控制器和公开 API 均独立；不修改 M300 的全局 ADC/DAC 初始化参数。

关闭 `ENABLE_U230_PCIE` 后仍可构建 M300。当前自动化覆盖上下文分派、U230 SPI/AXI/GPIO、参数拒绝和初始化失败状态，不能代替实板初始化或 LVDS 验证。

## 实板记录

2026-11-09 的详细构建、下载、诊断和验收状态见本仓库 `verification/u230/ad9361-init-20261109/`，以及 FPGA 工作树 `verification/u230/evidence/P2B/ad9361-init-board/`。以最终记录中的真实通过项为准；成功生成 bit 或主机单测通过均不代表 AD9361/LVDS 实板通过。


## 2026-11-09 验收结果与镜像选择

已在 `ad9361_control_ila_20261109/control_ila.bit` 观察镜像实测通过：2R2T LVDS DDR、RX/TX 各 61.44 MSPS，3 次完整初始化，每方向每次 10 秒四分量 PN 零错误；不匹配路径负向测试四分量均报 `0x2`，恢复正确路径后均为 `0x0`。最终 RX/TX 延时为 `0x20/0x40`。独立读回确认 BIST/数字回环关闭、DAC 恢复零源，协议错误计数为 0。

普通 SPI mode 1 镜像和保留其布局的诊断镜像存在控制数据 bit74 异常。它与成功观察镜像的 BUILD_ID 同为 `784d4a0d`，需要按 FPGA 证据 `summary.json` 中的完整路径和 SHA256 选择。当前不能把普通镜像视为可发布版本，不能把重新布局后通过视为根因已经修复。LVDS I/O delay、未约束时钟/端点及 CDC 覆盖仍待完整签核。本结果不代表主机 IQ 吞吐、射频性能或硬件时间戳通过。
