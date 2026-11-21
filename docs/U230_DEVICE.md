# U230 IQTAXI 统一设备入口

更新：2026-11-20。统一设备入口已支持连续 RX 和 SoapySDR 接收。接入方式及实板范围见 [U230 SoapySDR 接收](U230_SOAPYSDR.md)。原有 U230ControlDevice 专用 API 和示例继续可用。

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
- 语法校验不等于设备存在。当前libv3pcie支持的ID槽位由其NUM_FPGAS限制（本机0..4），实际设备由驱动probe分配第一个空槽；不从PCIe BDF推导ID。
- 成功构造必须通过GET_INFO的product/协议/nonce及control+LOCAL能力检查。BUILD_ID只记录身份，不替代能力协商。
- 一个对象持有一个U230ControlDevice，不先探测再重复打开，不初始化AD9361、不改变PPS/时间/参考设置，也不提交IQ DMA。
- 同ID不同别名/不同前导零地址共用现有ID级独占锁。忙时抛出错误，不覆盖对方会话。

当前profile给出product=`U230`、transport=`pcie`、frontend=`AD9361`及no-OS标称RF范围（非全范围实板签核）。公共RF方法需要通过可选接口显式初始化；公共时间/参考source/status/token与真实RF配置用法见[能力接口说明](U230_CAPABILITIES.md)。RX streamer 通过 `get_rx_stream()` 获取，RX mask 由 streamer 配置。公共 TX streamer、Device `set_channel_enable()` 和 DMA mode 选择仍待接入。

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

`ENABLE_U230_PCIE=OFF`时仍识别两个工厂名称，但明确报告not enabled，不依赖libv3pcie。Linux ON/OFF完整构建均已测试；本轮没有Windows交叉工具链，Windows只检查源选择/编译守卫，未声称Windows构建通过。

## 本轮证据与下一步

[Task1记录](../verification/u230/iqtaxi-integration-20261117/task1/README.md)：启用14项、禁用10项CTest；本机板上2052201e的GET_INFO只读工厂验证、重复独占/释放与前后安全状态检查通过。没有RF初始化、IQ DMA或bit下载。

[Task2记录](../verification/u230/iqtaxi-integration-20261117/task2/README.md)：启用15项、禁用10项CTest，公共时间/参考和RF配置已接入；实板完成不启动IQ DMA/不选择RF发射DMA源的控制测试和前后静音检查。

Task3已完成[能力审计](../verification/u230/iqtaxi-integration-20261117/task3/capability-audit.md)，但RX STOP不能取消DMA、TX无正常STOP；完整公共流生命周期未通过，Task4/5/6暂停。现可通过可选能力接口的`getStreamCapabilities()`只读查询，详见[公共能力](U230_CAPABILITIES.md)。新构建目录为`build/u230-task3` / `build/u230-task3-disabled`，ON16/OFF11项CTest；既有Task1/2构建不替换。现在不能将U230作为已支持的SoapySDR/GNU Radio/UHD设备交付给用户。
