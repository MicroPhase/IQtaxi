#ifndef SDR_API_U230_TX_STREAMER_HPP
#define SDR_API_U230_TX_STREAMER_HPP

#include "DataStream.hpp"
#include "U230TxStream.hpp"
#include <chrono>

namespace sdr { namespace api {

// Optional interface: leave the existing streamer vtable and bulk mode alone.
class API_EXPORT U230RealtimeTx {
public:
    virtual ~U230RealtimeTx() = default;
    virtual void enable_realtime_tx() = 0;
    // Zero outside an explicitly timed burst. Reconfiguration ends the burst.
    virtual uint32_t timed_sample_rate_hz() const = 0;
};

// Optional side interface on the U230 Device's tx_streamer. The native send
// methods accept planar CS16 or CF32 in arbitrary sample counts and assemble
// hardware packets across calls. An incomplete final packet is zero padded at
// EOB or STOP. Successful send counts host acceptance; successful STOP
// verifies packetized playback at the FPGA.
class API_EXPORT U230TxStreamer {
public:
    virtual ~U230TxStreamer() = default;
    // Set a nonzero absolute tick for the next stream's first sample. Must be
    // called while stopped, before set_stream_tx_start().
    virtual void set_start_tick(uint64_t tick) = 0;
    // Select TX1 (1), TX2 (2), or both (3) while stopped. Channels are ordered
    // by physical index. Concurrent RX must use the same mask and sample rate.
    virtual void set_channel_mask(uint8_t mask) = 0;
    // Wait for host queue space, returning 0 on timeout or STOP. Counts and
    // layouts match tx_streamer::send().
    virtual size_t send_for(const tx_streamer::buffs_type& buffers, size_t samples,
                            uint32_t format, std::chrono::microseconds timeout) = 0;
    virtual size_t send_for_with_metadata(const tx_streamer::buffs_type& buffers, size_t samples,
                            uint32_t format, const tx_packet_metadata& metadata,
                            std::chrono::microseconds timeout) = 0;
    // The last successful STOP's result. Throws before a successful STOP.
    // Report for the final hardware session. First/last ticks share its clock.
    virtual U230TxStreamReport playback_report() const = 0;
    // Includes previous sessions settled by RF reconfiguration.
    virtual uint64_t total_played_samples() const { return playback_report().samples_per_channel; }
};

inline U230TxStreamer* queryU230TxStreamer(tx_streamer& stream) noexcept
{
    return dynamic_cast<U230TxStreamer*>(&stream);
}

}} // namespace sdr::api
#endif
