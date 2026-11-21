#pragma once
#include <cstdint>
#include <chrono>
#include <limits>
#include <stdexcept>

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
    const __uint128_t count=__uint128_t(ticks)*Clock::period::den/
                            (__uint128_t(rate)*Clock::period::num);
    const auto limit=std::numeric_limits<Rep>::max();
    if(count>__uint128_t(limit) ||
       __int128_t(anchor.time_since_epoch().count())+__int128_t(count)>limit)
        throw std::invalid_argument("U230 TX scheduling interval exceeds host clock horizon");
    return Clock::time_point(Clock::duration(anchor.time_since_epoch().count()+Rep(count)));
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
