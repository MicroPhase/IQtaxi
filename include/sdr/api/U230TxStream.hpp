#ifndef SDR_API_U230_TX_STREAM_HPP
#define SDR_API_U230_TX_STREAM_HPP
#include <cstddef>
#include <cstdint>
#include <functional>

namespace sdr { namespace api {
struct U230TxStreamOptions {
    uint32_t packet_count = 4096;
    uint32_t packets_per_dma = 256;
    uint32_t channel_mask = 3; // 1: TX1, 2: TX2, 3: both; must match concurrent RX.
    bool use_queued_dma = true; // Falls back only when the queue ABI is unavailable.
    uint32_t queue_depth = 8;
    uint32_t sample_rate_hz = 61440000; // Must match the already configured RF rate.
    uint64_t first_tick = 0; // Absolute link-domain sample tick; 0: choose current hardware time + lead_ticks.
    uint64_t lead_ticks = 12288000; // 200 ms at 61.44 MSPS, before first sample.
};
struct U230TxStreamReport {
    uint64_t packets = 0, bytes = 0, dma_count = 0, samples_per_channel = 0;
    // Inclusive absolute sample ticks, per enabled channel (not RF antenna time).
    uint64_t first_tick = 0, last_tick = 0, max_reissue_gap_ns = 0;
    uint64_t max_fill_ns = 0, max_dma_wait_ns = 0;
    bool queued_dma = false;
};
// Fill SC16 payload only. The library writes IQTAXI headers and checks timing.
// Compact payload uses physical channel order: mask1 CH0, mask2 CH1,
// mask3 CH0/CH1 interleaved per tick; TX 32-bit word is low Q, high I.
// first_sample counts sample instants per channel from the start of the session.
// Absolute tick = report.first_tick + first_sample + local_sample_index.
// 4096-byte packet: 1020 ticks for mask1/2, 510 for mask3; no silent tail pad.
// The callback runs synchronously and must keep up with the selected RF rate.
using U230TxPayloadProducer = std::function<void(uint8_t* payload, size_t bytes,
                                               uint64_t first_sample)>;
// Return true after filling one complete 4080-byte payload. Return false
// only when the source is closed and drained. False submits no data for this
// call. A streaming source must bound any wait and report starvation as an
// error. Timing and channel order are the same as U230TxPayloadProducer.
using U230TxPacketSource = std::function<bool(uint8_t* payload, size_t bytes,
                                             uint64_t first_sample)>;
}} // namespace
#endif
