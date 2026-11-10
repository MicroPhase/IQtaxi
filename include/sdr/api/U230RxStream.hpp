#ifndef SDR_API_U230_RX_STREAM_HPP
#define SDR_API_U230_RX_STREAM_HPP
#include <cstddef>
#include <cstdint>
#include <functional>

namespace sdr { namespace api {

// 连续采样一段已知包数；相邻 DMA 之间不重新 ARM，不存在有限 capture 的采样空档。
// packet_count 是整次采集长度，不是 FPGA 缓冲容量。当前诊断 API 使用固定 4096 字节包。
struct U230RxStreamOptions {
    uint32_t packet_count = 4096;
    uint32_t packets_per_dma = 64; // 默认 256 KiB；1..1024 包（4 MiB 驱动上限）。
    uint32_t queue_depth = 8;
    uint32_t channel_mask = 1; // 1：RX0；3：RX0/RX1 按同一采样时刻交织。
    uint32_t sample_rate_hz = 61440000; // 声明值；调用前必须完成 RF 采样率配置。
};

struct U230RxStreamReport {
    uint64_t dma_count = 0, packets = 0, bytes = 0, samples_per_channel = 0;
    uint64_t first_tick = 0, last_tick = 0;
    // 用户态上一笔 ioctl 返回到下一笔调用入口，包含 copy/线程调度；不含内核准备描述符时间。
    uint64_t max_reissue_gap_ns = 0, max_copy_ns = 0;
    uint32_t software_queue_high_water = 0, fpga_queue_high_water = 0;
};

// 指针只在回调期间有效。回调由消费线程串行调用，必须及时返回；不可调用同一设备的 IQ/RF 写操作。
using U230RxPacketConsumer = std::function<void(const uint8_t*, size_t)>;

}} // namespace sdr::api
#endif
