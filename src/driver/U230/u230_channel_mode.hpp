#pragma once
#include "u230_r1_rate.hpp"
#include "../../../include/sdr/api/U230Time.hpp"
#include <cstdint>
#include <chrono>
#include <limits>
#include <stdexcept>
#include <string>

namespace sdr { namespace driver { namespace u230 {
inline bool valid_channel_mask(uint32_t mask) { return mask>=1 && mask<=3; }
inline unsigned channel_count(uint32_t mask) {
    if(!valid_channel_mask(mask))throw std::invalid_argument("U230 channel mask must be 1, 2 or 3");
    return mask==3 ? 2u : 1u;
}
// Logical compact stream lane -> physical zero-based RF channel.
inline unsigned physical_channel(uint32_t mask,unsigned lane) {
    if(lane>=channel_count(mask))throw std::invalid_argument("U230 stream channel index out of range");
    return mask==2 ? 1u : lane;
}
inline uint64_t ticks_per_packet(uint32_t mask) { return 1020/channel_count(mask); }
inline void validate_tx_grid(uint32_t mask, uint32_t rate, uint64_t start, bool r1 = false) {
    if ((r1 || rate > native_max_hz) && (!valid_r1_rate(rate) || mask != 1 || (start & 1u)))
        throw std::invalid_argument("U230 R1 TX requires channel 0 and an even start tick");
}
inline uint64_t checked_last_tick(uint64_t first, uint64_t packets, uint64_t step) {
    if(!packets || !step || packets>std::numeric_limits<uint64_t>::max()/step ||
       packets*step-1>std::numeric_limits<uint64_t>::max()-first)
        throw std::invalid_argument("U230 session crosses the 64-bit timestamp wrap");
    return first+packets*step-1;
}
// Convert a relative FPGA sample interval without floating-point rounding or
// unchecked casts/addition to the signed host steady-clock representation.
inline std::chrono::steady_clock::time_point checked_startup_deadline(
        std::chrono::steady_clock::time_point anchor,uint64_t ticks,uint32_t rate) {
    using Clock=std::chrono::steady_clock;
    using Rep=Clock::duration::rep;
    if(!ticks || !rate)throw std::invalid_argument("U230 invalid TX scheduling interval");
    constexpr auto limit = std::numeric_limits<Rep>::max();
    constexpr auto period_num = uint64_t(Clock::period::num);
    static_assert(period_num <= UINT64_MAX / UINT32_MAX, "steady clock divisor must fit uint64_t");
    uint64_t count;
    try {
        count = sdr::api::u230ScaleTime(ticks, Clock::period::den, uint64_t(rate) * period_num);
    } catch (const std::overflow_error&) {
        throw std::invalid_argument("U230 TX scheduling interval exceeds host clock horizon");
    }
    const auto anchor_count = anchor.time_since_epoch().count();
    if (count > uint64_t(limit) || anchor_count > limit - Rep(count))
        throw std::invalid_argument("U230 TX scheduling interval exceeds host clock horizon");
    return Clock::time_point(Clock::duration(anchor_count + Rep(count)));
}
struct TxClockSample {
    uint64_t tick;
    std::chrono::steady_clock::time_point before, after;
};

// The first DMA is already reaped. At high rates even half the
// snapshot latency can exceed the time covered by the first batch.
// Release the next DMA at the earliest plausible launch, but cap early
// backpressure at one FIFO time relative to the midpoint estimate.
// The DAC still enforces the original, exact first tick.
inline std::chrono::steady_clock::time_point tx_continuation_deadline(
        const TxClockSample& s, uint64_t first, uint32_t rate, uint64_t packet_ticks)
{
    if (s.tick >= first) return s.after;
    const auto earliest = checked_startup_deadline(s.before,first-s.tick,rate);
    const auto fifo = checked_startup_deadline({},32*packet_ticks,rate).time_since_epoch();
    const auto half = (s.after-s.before)/2;
    if (half <= fifo) return earliest;
    return checked_startup_deadline(s.before+(half-fifo),first-s.tick,rate);
}

// The FPGA latch occurs somewhere between the command and the final read.
// Only refresh a successful but ambiguous sample, never a failed command.
template<class Snapshot>
TxClockSample tx_launch_sample(uint64_t first, uint32_t rate, Snapshot snapshot)
{
    for (unsigned attempt=0; attempt<2; ++attempt) {
        const auto s = snapshot();
        if (!first) return s;
        if (first <= s.tick)
            throw std::invalid_argument("TX first timestamp is not in the future: requested=" +
                std::to_string(first) + " current=" + std::to_string(s.tick) +
                " rate=" + std::to_string(rate) + " explicit=1");
        if (s.after < checked_startup_deadline(s.before, first-s.tick, rate)) return s;
    }
    throw std::invalid_argument("U230 TX first timestamp overlaps both clock reads: requested=" +
                                std::to_string(first));
}
inline void validate_peer_mode(uint32_t mask,uint32_t rate,bool active,uint32_t peer_mask,uint32_t peer_rate) {
    (void)channel_count(mask);
    if(active && (mask!=peer_mask || rate!=peer_rate))
        throw std::invalid_argument("U230 RX/TX must use the same channel mask and sample timebase");
}
// Caller holds the device transaction lock, has drained its previous direction,
// and has not submitted DMA. An active peer must never receive a mask write.
template<class Read,class Write>
void prepare_channel_mode(bool tx,uint32_t mask,uint32_t rate,bool peer_active,
                          uint32_t peer_mask,uint32_t peer_rate,Read read,Write write) {
    validate_peer_mode(mask,rate,peer_active,peer_mask,peer_rate);
    constexpr uint32_t rx=0x44a20000, tr=0x44a20100;
    const uint32_t rx_cap=read(rx+4), tx_cap=read(tr+4);
    const bool rx_pair=(rx_cap&0x1000)!=0, tx_pair=(tx_cap&0x10)!=0;
    if(rx_pair!=tx_pair)throw std::invalid_argument("U230 inconsistent paired-mode capabilities");
    const bool paired=rx_pair && tx_pair;
    if(mask==2 && (!paired || !(rx_cap&0x800) || !(tx_cap&8)))
        throw std::invalid_argument("U230 FPGA lacks paired RX2/TX2 single-channel capability");
    const uint32_t own=tx?tr:rx, peer=tx?rx:tr;
    if(peer_active && read(peer+0x10)!=mask)
        throw std::runtime_error("U230 active peer channel mask readback mismatch");
    if(!peer_active || !paired)write(own+0x10,mask);
    if(read(own+0x10)!=mask || (paired && read(peer+0x10)!=mask))
        throw std::runtime_error("U230 common channel mode readback mismatch");
}
}}}
