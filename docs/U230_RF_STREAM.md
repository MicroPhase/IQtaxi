# U230 底层 RF 诊断示例

本页只说明 `u230_rf_stream` 诊断工具；公共连续/定时流见
[Device API](U230_DEVICE.md)，当前实测范围见 [LTE 检查点](U230_LTE_20261216.md)。

初始化先调用 `initializeAd9361`（包括 LVDS 数字校准和 PN 正负向验证），通过 `U230Ad9361Options` 设置 RX/TX LO、带宽和采样率。随后调用 `configureRfStream`，由同一个 no-OS 上下文设置端口、手动 RX 增益和 TX 衰减，并关闭 PRBS/BIST 与所有数字回环。RX 四分量选择正常 ADC、二补码符号扩展，TX 四分量选择外部用户样本或零源。配置期间排斥 RX/TX 会话，核对配置读回后返回报告；失败尝试静音，并要求重新初始化。

默认只接收：`tx_enable=false`，DAC 零源，TX1/TX2 衰减 89.75 dB。启用 TX 时默认衰减 60 dB；两路可独立配置。`muteRfTx` 必须在两个流函数都退出后执行，读回核对最大衰减和零源。该操作是数字静音与最大衰减，不等于关闭 RF PLL。

`u230_rf_stream` 提供 `--mask 1|2|3`（默认 3），支持 `--mode rx|tx|duplex`。每次运行独立初始化，不继承上一程序的 no-OS 状态。必须显式给出 RX LO，发射还必须显式给出 TX LO。先 `--help` 查看全部参数。

```bash
# 从 IQTAXI 仓库根目录设置本地构建。
export IQTAXI_ROOT="$PWD"
export LD_LIBRARY_PATH="$IQTAXI_ROOT/build/src/driver:$IQTAXI_ROOT/build/src/core:/usr/local/lib:${LD_LIBRARY_PATH:-}"
"$IQTAXI_ROOT/build/src/example/u230_rf_stream" --help
# 确认频点和端口接线后，用实际 Hz 替换 RX_LO_HZ/TX_LO_HZ。
"$IQTAXI_ROOT/build/src/example/u230_rf_stream" --run --mode rx \
  --rx-lo RX_LO_HZ --rx-port 0 --rx-gain 20 --mask 2 --packets 4096
"$IQTAXI_ROOT/build/src/example/u230_rf_stream" --run --mode duplex \
  --rx-lo RX_LO_HZ --tx-lo TX_LO_HZ --rx-port 0 --tx-port 0 \
  --rx-gain 20 --tx-attenuation-mdb 60000 --mask 2 --packets 4096
```

RX port 0/1/2 是 AD9361 A/B/C balanced，TX port 0/1 是 TXA/TXB；还需要按板级原理图确认外部连接器映射。示例不自动假设哪个 RF 口接天线或衰减线。

TX 用预生成周期表产生两路复数单音：ch0 为 Fs/64、ch1 为 Fs/32；61.44 MSPS 时分别偏离 LO 960 kHz、1.92 MHz。SC16 峰值默认 2048，DAC 取高 12 位。RX 为低 12 位的二补码符号扩展到 16 位，双路包内顺序 I0/Q0/I1/Q1，单路仅选中通道 I/Q 紧凑排列；TX 的 IQTAXI 字序由统一 codec 处理，不能把 RX 字节直接当 TX 发回。

接收库逐包检查包长、序号和时间连续性。示例对幅度做抽样 RMS/削顶统计，输出 `RF_TRANSPORT_COMPLETE`，不宣称 RF 信号质量通过。`--output` 保存带 16 字节包头的 IQTAXI 原始流，同时生成 `FILE.meta.json`，包含物理通道、mask、采样率、方向、BUILD_ID 和 sample-tick 单位；磁盘必须跟上所选通道带宽。sidecar 是格式描述，不是会话完成标记，原始文件仍须检查完整性。duplex 的 RX 在 TX 前启动，额外接收 60000 包以覆盖 TX 的 200 ms 预留和结束区间。

真实 RF 会引入滤波、噪声、增益、相位及频偏，不能用内部数字回环的逐样本相等判据。验收应先外部信号源接收，再由另一设备观察两路 TX 单音，最后通过明确的链路检测标记或调制帧序列评估射频传输。单靠 DMA 零错误不能证明空口无误码。



默认诊断工具和当前公共 streamer 的停止/分片接口不同，不要混用参数。
RF 流验证连续性、RMS 和削顶率；只有内部数字回环可使用逐样本相等判据。
