# U230 IQTAXI Task 1 — 工厂身份与控制会话接入

日期：2026-11-17。本轮按已确认的上位机集成计划顺序开发，仅完成 Task 1；不代表 Task 2–7、插件或通用连续流完成。未 commit/tag/merge/push。

## 实现

- `Device::makeDevice("U230", addr)` 和 `"U230_PCIE"` 创建独立 `u230_device_impl`；共享精确名称谓词，不进入 M300/XDMA 路径。
- 空地址=ID0，十进制规范化；拒绝符号、空白、路径、嵌入NUL、尾字符和int溢出。合法语法不保证驱动里有相应ID。
- 后端只持有一个现有 U230ControlDevice，由其完成 nonce/product/protocol/control+LOCAL 能力验证及规范化ID的独占锁；不先探测再重复打开、不自动初始化RF。
- 内部 `u230::probe` 探测显式ID（默认0），保留 available / invalid_address / busy / permission_denied / not_found / incompatible / transport_error 及诊断；不是全系统枚举。
- 新增 U230AccessError（system_error子类）区分打开/独占访问失败与打开后的控制DMA失败。相同errno在DMA阶段不再误报为没有设备/设备忙。
- profile仅发布U230/pcie/AD9361身份，数值范围全0表示尚未发布控制能力；未实现的公共RF/时间/streamer方法均明确抛不支持，不能冒充可用。

## 验证与红绿记录

1. 原基线13项CTest通过：`baseline-ctest.log`。
2. 最初新增工厂断言观察到缺少U230注册：`factory-red.log`。随后发现继承的LD_LIBRARY_PATH会优先加载系统旧库；一次测试出现缺少新后端RTTI符号，确认是加载路径而非C++链接缺失。CTest已明确使用本次构建库路径，完整测试也固定LD_LIBRARY_PATH。
3. 为排除上述加载环境对红测试的影响，另在证据目录复制HEAD原始 `device.cpp`，用同一新构建库/同一外部传输mock重放：`local-registration-red.log` 返回1、报告缺少U230；不链接旧工厂实现时 `local-registration-green.log` 返回0。命令/退出码见 `registration-red-green.json`。未回写或回退工作区源码。
4. 新增错误阶段回归先复现DMA ENODEV被误报为发现失败：`classification-red.log`；引入访问异常类型后通过：`classification-green.log`。
5. 当前启用U230完整构建及14项CTest、关闭U230完整构建及10项CTest通过：`ctest-on.log`、`ctest-off.log`，最终复核见 `verification.json`。
6. 关闭版libsdr_driver无libv3pcie依赖、无未解析fpga_*符号；新增两个实现TU及factory测试通过 `-Wall -Wextra -Werror -fsyntax-only`：`build-compatibility.json`。整个旧项目仍可能有既有警告，不宣称全项目warning-free。
7. 新测试只替换外部v3pcie函数，真实Device工厂、U230ControlDevice、协议和OS flock均执行；使用进程唯一虚拟ID避开物理ID0的锁。覆盖别名、旧设备名称排除、地址、profile、单次GET_INFO、所有未实现方法无DMA、重复独占/释放、错误product/nonce/version/seq/capabilities/status、打开失败、短DMA、超时和错误阶段分类。

## 实板范围

`factory-board-probe.cpp` 通过实际新构建库调用内部probe及公共Device工厂，检查两个名称×空/0/000三个地址，以及同ID重复busy和对象销毁后再打开。

实际结果：ID0、BUILD_ID=2052201e、capabilities=0xf，全部通过。只发送GET_INFO；未进行RF初始化、IQ DMA、scratch写入、校时/参考配置、bit下载或驱动替换。前后独立安全检查程序读取状态，确认RX/TX空闲、pending0、errors0、四路DAC零源、TX衰减89.75dB、BIST/回环关闭、reference/time关闭、raw16=42580；没有残留/dev/v3pcie使用者。

见 `board-results.json`、`board-factory.log`、`board-preflight-final-state.log`、`board-postflight-final-state.log`。该结果不是收发/时间API新路径验证，也不扩大2052201e的时序签核范围。

## 构建位置和版本记录

- 原始HEAD、分支、未提交状态及499个原有文件哈希：`before.json`；先前改动：`before.patch`。
- ON构建：仓库 `build/u230-integration/`；OFF构建：`build/u230-disabled/`，均在既有忽略目录下。不覆盖原 `build/src/driver`、系统库或驱动。
- 实际命令、退出码、日志及最终源码/产物身份：`verification.json`、`final-inputs.json`、`runtime-ldd.log`。
- Linux ON/OFF均实测。没有Windows交叉编译工具链，本轮仅核对Windows源选择/守卫，未宣称Windows构建通过。
- 按用户要求在本会话顺序开发，未派生子代理；已进行本地差异/异常路径自查，未声称完成独立外部代码评审。

## 下一步

Task2接公共可选时间/参考能力与真实RF配置，随后Task3审计持续流/有界停止/取消/尾包的现硬件表达能力。若现协议不能表达，不重启有限会话冒充无间隙连续，也不自动修改RTL/驱动。SoapySDR/GNU Radio/UHD仍不发布U230支持。
