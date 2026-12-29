#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace sdr { namespace driver {
class u230_tx_streamer;

namespace u230 {
struct TxPullTiming {
    int64_t entered_us = 0, ready_us = 0, taken_us = 0;
    unsigned partial = 0;
    int64_t locked_us = 0, published_us = 0;
    bool waited = false;
    // Includes notification, dispatch and mutex reacquisition. Only a
    // consumer that saw an empty queue can measure this interval.
    int64_t dispatch_us() const { return waited ? taken_us - published_us : 0; }
};

enum class TxPolicy { legacy, batch, feedback };
inline TxPolicy realtime_tx_policy() {
    const auto* mode=std::getenv("IQTAXI_U230_RT_TX_POLICY");
    if (!mode || !std::strcmp(mode,"legacy")) return TxPolicy::legacy;
    if (!std::strcmp(mode,"batch")) return TxPolicy::batch;
    if (!std::strcmp(mode,"feedback")) return TxPolicy::feedback;
    throw std::invalid_argument("IQTAXI_U230_RT_TX_POLICY must be legacy, batch or feedback");
}

// A 125 MHz bus, units of 1024 cycles at <=1 committed slot. One wrap
// takes >=536 ms. Never infer a deadline or a free DMA credit from a probe.
struct TxWatermark {
    explicit TxWatermark(unsigned cap): limit(cap), maximum(cap) {}
    unsigned limit, maximum, low=0, healthy=0;
    int64_t previous_us=0;
    uint16_t previous=0;
    int observe(uint32_t status, int64_t now_us) {
        const uint16_t counter=uint16_t(status>>16);
        const uint16_t delta=uint16_t(counter-previous);
        const auto elapsed=now_us-previous_us;
        const bool valid=previous_us && elapsed>=50000 && elapsed<=250000;
        previous=counter;
        previous_us=(status & 0x80u) ? now_us : 0;
        if (!valid || !previous_us) { low=healthy=0; return -1; }
        const auto permille=int(int64_t(delta)*1024*1000/(125*elapsed));
        if (permille>1010) { low=healthy=0; return -1; }
        low=permille>=250 ? low+1 : 0;
        healthy=permille<=50 ? healthy+1 : 0;
        if (low==2) { if (limit>1) --limit; low=0; }
        if (healthy==5) { if (limit<maximum) ++limit; healthy=0; }
        return permille;
    }
};

// Private target of U230TxPacketSource. Only the synchronous pump reads the
// snapshot, taken under the queue lock by the same thread as the last pull.
// Other sources retain the public bool contract: false always means EOF.
struct LiveTxSource {
    u230_tx_streamer* stream;
    bool submit_ready;
    TxPolicy policy = TxPolicy::legacy;
    // Optional callback keeps standalone pump users independent of the streamer.
    unsigned (*take_ready)(u230_tx_streamer*,uint8_t*,unsigned,TxPullTiming*) = nullptr;
    mutable bool empty_open = false;
    mutable TxPullTiming timing{};
    unsigned preload_limit = 0; // zero keeps the negotiated DMA batch size
    // Live R1 only: worker-owned producer wait time, separate from DMA stalls.
    int64_t* idle_us = nullptr;
    bool operator()(uint8_t* payload, size_t bytes, uint64_t) const;
};
}
}}
