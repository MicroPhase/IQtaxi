# U230 真实射频流入口

> **2026-11-17 状态说明：** 本文主要记录 RF 示例的配置和安全边界，文末“本轮离线验证”属于 2026-11-11/12 的历史范围；后续数字流、定时/PPS 与 GPS 驯服已有实板结果，但仍不代表 RF/空口验收。统一Device工厂及公共RF/时间/参考控制已完成Task1/2（见[能力接口](U230_CAPABILITIES.md)）；通用streamer/插件及开放式流尚未完成，见[当前状态](U230_STATUS.md)。

2026-11-11：新增 `configureRfStream`、`muteRfTx` 和 `u230_rf_stream`。软件已构建并进行离线测试；尚未进行实际 RF/空口验收。

初始化先调用 `initializeAd9361`（包括 LVDS 数字校准和 PN 正负向验证），通过 `U230Ad9361Options` 设置 RX/TX LO、带宽和采样率。随后调用 `configureRfStream`，由同一个 no-OS 上下文设置端口、手动 RX 增益和 TX 衰减，并关闭 PRBS/BIST 与所有数字回环。RX 四分量选择正常 ADC、二补码符号扩展，TX 四分量选择外部用户样本或零源。配置期间排斥 RX/TX 会话，核对配置读回后返回报告；失败尝试静音，并要求重新初始化。

默认只接收：`tx_enable=false`，DAC 零源，TX1/TX2 衰减 89.75 dB。启用 TX 时默认衰减 60 dB；两路可独立配置。`muteRfTx` 必须在两个流函数都退出后执行，读回核对最大衰减和零源。该操作是数字静音与最大衰减，不等于关闭 RF PLL。

`u230_rf_stream` 提供 `--mask 1|2|3`（默认 3），支持 `--mode rx|tx|duplex`。每次运行独立初始化，不继承上一程序的 no-OS 状态。必须显式给出 RX LO，发射还必须显式给出 TX LO。先 `--help` 查看全部参数。

```bash
# 环境按实际构建位置设置；以下为当前工作站。
export IQTAXI_ROOT=/home/wcc/mp_demo/custom_api/MICROPHASE_IQ_TAXI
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


## 配对通道与时间戳契约（2026-11-12）

AD9361、ADI、LVDS 始终物理 2R2T，不能用主机单路选项改变芯片模式：

| mask | 物理配对 | PCIe 紧凑载荷 | 每 4096-byte 包的采样 tick |
| --- | --- | --- | --- |
| 1 | RX1/TX1（内部 CH0） | CH0(t), CH0(t+1), ... | 1020 |
| 2 | RX2/TX2（内部 CH1） | CH1(t), CH1(t+1), ... | 1020 |
| 3 | RX1+RX2/TX1+TX2 | CH0(t), CH1(t), CH0(t+1), CH1(t+1), ... | 510 |

全双工两方向必须同 mask、同采样率，只运行其中一方向也设置共同模式。不支持 RX1+TX2 等交叉组合。第二方向启动前会先核验活动 peer 的 mask/rate，不匹配在 ARM/START 或 DMA 提交前拒绝；匹配时不重新写 mask。未选 TX 物理通道数字填零不保证 RF 关闭，会话结束仍须 `muteRfTx`。

时间戳以每通道采样时刻计数，与有效通道数无关。头部 tick=T，包内第 k 个时刻为 T+k，每通道报告样本数为 `packet_count*ticks_per_packet(mask)`，末样本为 `first_tick+samples_per_channel-1`。RX 使用源捕获 tick，不用 PCIe 到达时间；TX 包头指定绝对 link 用户 DAC 交付 tick。producer 的 `first_sample` 是相对会话起点的偏移，不能直接当绝对硬件 tick。ADI/LVDS/RF 管线固定延迟不包含在用户边界时间里。主机对 64-bit tick 回绕、未来 tick 合法性及 steady-clock 等待范围作显式检查。

切换流程固定为：两方向结束 → 消费所有 DMA 完成 → 关闭 ring → RX 排空/FLUSH 回 IDLE、TX 清理并等待 link 复位确认 → 写任意共同 mask 别名 → 读回 RX/TX → 重新启动。禁止运行时切换，包括同值写；DRAINED、命令 pending、停钟未确认清理及故障隔离也不能切换。超时不等于取消，不能自动重试/覆盖未知所有权的缓冲；TX sticky format fault 需要明确全局复位恢复，不会被普通 FLUSH 清除。

新镜像能力应为 RX CSR `0x44a20004=0x1e03`、TX `0x44a20104=0x1f`，以能力位而不是 BUILD_ID 猜测功能。mask=2 必须具备两侧 CH1-only 和共同模式能力；旧镜像仅保留 legacy 1/3，不能声称具有硬件共同互锁。新镜像会拒绝旧主机在活动 peer 期间重复写 mask 的用法。

三个示例 `u230_rx_stream`、`u230_tx_duplex`、`u230_rf_stream` 均支持 `--mask 1|2|3`；mask2 的标记/单音对应真正 CH1（Fs/32），不是把 CH0 内容改名。两个 RX 输出入口均保存同名 `.meta.json`。原始协议包头不含 mask/rate，不能丢失 sidecar 后靠 payload 猜通道。

本轮是离线功能与回归验证，不代表新 bit、STA/CDC、RF 实测或长期吞吐验收通过。srsRAN/OAI 后续适配还需完成按采样率的时间换算、采样时间同步、应用调度提前量、迟到/欠载处理及 RF 边界延迟标定；尚未实现或验证这些应用后端。上述 `--run` 命令仅为未来有明确接线/频点与发射授权后的操作示例，本轮未执行。
