# U230 IQTAXI 统一设备入口

更新：2026-11-23。统一设备入口支持公共连续 RX/TX。应用接入见 [GNU Radio 原生块](U230_GNURADIO.md)与 [SoapySDR/Gqrx](U230_SOAPYSDR.md)。原有 `U230ControlDevice` 专用 API 和示例继续可用。

## 打开设备

```cpp
#include <sdr/api/Device.hpp>
#include <iostream>

int main()
{
    auto device = sdr::api::Device::makeDevice("U230", "0");
    std::cout << device->get_profile().product << ' '
              << device->get_profile().transport << '\n';
} // 释放会话和设备独占锁
```

- 名称支持 `U230`、`U230_PCIE`；不借用 M300/XDMA 名称。
- 地址是十进制非负 FPGA ID；空字符串选择0，`"000"`规范化为`"0"`。拒绝符号、空白、十六进制、路径、嵌入NUL和超过int范围的值。
- 语法校验不等于设备存在。当前libant_pcie支持的ID槽位由其NUM_FPGAS限制（本机0..4），实际设备由驱动probe分配第一个空槽；不从PCIe BDF推导ID。
- 成功构造必须通过GET_INFO的product/协议/nonce及control+LOCAL能力检查。BUILD_ID只记录身份，不替代能力协商。
- 一个对象持有一个U230ControlDevice，不先探测再重复打开，不初始化AD9361、不改变PPS/时间/参考设置，也不提交IQ DMA。
- 同ID不同别名/不同前导零地址共用现有ID级独占锁。忙时抛出错误，不覆盖对方会话。

当前profile给出product=`U230`、transport=`pcie`、frontend=`AD9361`及no-OS标称RF范围（非全范围实板签核）。公共RF方法需要通过可选接口显式初始化；公共时间/参考source/status/token与真实RF配置用法见[能力接口说明](U230_CAPABILITIES.md)。Device `set_channel_enable()` 和 DMA mode 选择仍不支持。

## 公共连续收发

- 同一个 `Device` 通过 `get_rx_stream()`、`get_tx_stream()` 各取一个方向的流，共用设备租约。停流时配置物理通道 mask `1`、`2` 或 `3`；双工必须同 mask、同采样率。使用匹配的 bit、模块和用户库，由运行时能力/ABI 决定能否启动。
- RX 支持按应用请求拆拼，首样本 tick 属于实际返回的数据。CS16 保留 12 位 ADC 符号扩展，CF32 的 I/Q 分量除以 2048。时间基准和代次见[能力说明](U230_CAPABILITIES.md)。
- 公共 TX 接收按通道分开的 CS16/CF32 缓冲区，每次提交整包。`get_max_num_samps()` 返回每通道包大小：单路 1020、双路 510。处理短写，从返回的样本偏移继续；`queryU230TxStreamer()` 提供 `send_for()`、通道设置和 `playback_report()`。写入返回的是主机接收数量，正常 STOP 后的报告才用于核对 FPGA 播放样本数和首末 tick。
- 不接收任意尾包，不通过补零或截断伪造精确突发。真实 RX DMA 结算超时后的同代次取消已实测；TX 断供恢复有证据，但真实 TX DMA 结算超时仍待验收。不把超时当作完成或缓冲区可用。

## 指定ID探测（内部插件辅助接口）

`src/driver/U230/u230_discovery.hpp` 提供内部辅助函数：

```cpp
namespace u230 = sdr::driver::u230;
auto result = u230::probe("0");
if (result.status == u230::probe_status::available) {
    // result.info: canonical addr、fpga_id、build_id、capabilities
}
```

这不是公共全系统枚举API。只探测显式ID（空值为0）并在返回前释放句柄；不扫描`/dev`或盲试所有板卡。状态区分invalid_address、busy、permission_denied、not_found、incompatible、transport_error，失败只返回诊断，不返回陈旧设备信息。

访问/独占锁失败通过新增 `U230AccessError : std::system_error` 区分；旧的system_error捕获方式仍适用。打开后控制DMA即便返回ENODEV/EAGAIN，也归类transport_error，不能报告为“没有设备/设备忙”，更不能自动重试或重置。

## 构建与库路径

本轮构建目录在已忽略的 `build/` 内，既有 `build/src/driver` 和系统安装未替换：

```bash
cmake -S . -B build/u230-task2 -DENABLE_U230_PCIE=ON \
  -DENABLE_UHD_IQTAXI=OFF -DENABLE_SOAPYSDR_IQTAXI=OFF \
  -DENABLE_GNURADIO_IQTAXI=OFF
cmake --build build/u230-task2 -j4
export LD_LIBRARY_PATH="$PWD/build/u230-task2/src/driver:$PWD/build/u230-task2/src/core:/usr/local/lib"
ctest --test-dir build/u230-task2 --output-on-failure
```

系统LD_LIBRARY_PATH可能先找到旧的同SONAME库，必须记录实际`ldd`结果，不能只凭编译成功确认运行新代码。新增factory的CTest已显式固定本次构建库路径。

`ENABLE_U230_PCIE=OFF`时仍识别两个工厂名称，但明确报告not enabled，不依赖libant_pcie。Linux ON/OFF完整构建均已测试；本轮没有Windows交叉工具链，Windows只检查源选择/编译守卫，未声称Windows构建通过。

## 验证记录

[Task1记录](../verification/u230/iqtaxi-integration-20261117/task1/README.md)：启用14项、禁用10项CTest；本机板上2052201e的GET_INFO只读工厂验证、重复独占/释放与前后安全状态检查通过。没有RF初始化、IQ DMA或bit下载。

[Task2记录](../verification/u230/iqtaxi-integration-20261117/task2/README.md)：启用15项、禁用10项CTest，公共时间/参考和RF配置已接入；实板完成不启动IQ DMA/不选择RF发射DMA源的控制测试和前后静音检查。

`2052201e` 的[旧能力审计](../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)仅用于追溯当时的 STOP 缺口。`2052203c` 的[公共双工与复测代码](../verification/u230/iqtaxi-integration-20261117/app-tx-2052203c-20261121/README.md)和[真实 RX 超时证据](../verification/u230/iqtaxi-integration-20261117/app-2052203c-20261121/README.md)是后继记录。GNU Radio 和 Soapy 的已测范围见[总状态](U230_STATUS.md)，不包含 UHD 或发布级长测。
