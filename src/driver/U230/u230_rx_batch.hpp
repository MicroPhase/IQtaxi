#pragma once

#include "sdr/api/U230RxStream.hpp"
#include "u230_channel_mode.hpp"

namespace sdr { namespace driver { namespace u230 {

// Private opt-in marker carried through the existing synchronous callback
// interface. Direct capture callers keep their fixed-length DMA contract.
struct LiveRxConsumer {
    api::U230RxPacketConsumer consume;
    bool align_ms = true;
    bool drop_full = false;
    void operator()(const uint8_t* data, size_t bytes) const { consume(data, bytes); }
};

// Split each millisecond into equal time intervals small enough to respect
// the cap. Round cumulative packet positions up, carrying the fractional
// remainder across descriptors, including those posted before ARM.
class RxBatch {
public:
    RxBatch(const api::U230RxStreamOptions& options, const api::U230RxPacketConsumer& consumer)
        : minimum(options.packets_per_dma)
    {
        const auto* live = consumer.target<LiveRxConsumer>();
        if (minimum <= 1 || !options.timed_start || options.packet_count ||
            !live || !live->align_ms) return;
        const unsigned packet_rate = 1000 * ticks_per_packet(options.channel_mask);
        const unsigned rate = options.sample_rate_hz;
        if (rate < packet_rate) return; // Cannot complete one packet per ms.
        const unsigned per_ms = (rate + packet_rate - 1) / packet_rate;
        const unsigned parts = (per_ms + minimum - 1) / minimum;
        divisor = packet_rate * parts;
        minimum = rate / divisor;
        remainder = rate % divisor;
        phase = divisor - 1;
    }

    // For any initial phase p in [0, divisor), the next N descriptors
    // carry N*minimum + floor((p + N*remainder)/divisor) packets.
    // Bound the entire STOP window, not each slot independently.
    uint64_t min_packets(unsigned slots) const
    {
        return uint64_t(slots)*minimum + uint64_t(slots)*remainder/divisor;
    }
    unsigned next()
    {
        phase += remainder;
        if (phase < divisor) return minimum;
        phase -= divisor;
        return minimum + 1;
    }

private:
    unsigned minimum, divisor = 1, remainder = 0, phase = 0;
};

}}}
