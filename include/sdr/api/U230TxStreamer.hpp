#ifndef SDR_API_U230_TX_STREAMER_HPP
#define SDR_API_U230_TX_STREAMER_HPP

#include "DataStream.hpp"
#include "U230TxStream.hpp"
#include <chrono>

namespace sdr { namespace api {

// Optional side interface on the U230 Device's tx_streamer. The native send
// methods accept planar CS16 or CF32 with whole packets per channel. Use
// get_max_num_samps() as the packet size and retry short writes. Successful
// send counts host acceptance; successful STOP verifies playback at the FPGA.
class API_EXPORT U230TxStreamer {
public:
    virtual ~U230TxStreamer() = default;
    // Select TX1 (1), TX2 (2), or both (3) while stopped. Channels are ordered
    // by physical index. Concurrent RX must use the same mask and sample rate.
    virtual void set_channel_mask(uint8_t mask) = 0;
    // Wait for host queue space, returning 0 on timeout or STOP. Counts and
    // layouts match tx_streamer::send().
    virtual size_t send_for(const tx_streamer::buffs_type& buffers, size_t samples,
                            uint32_t format, std::chrono::microseconds timeout) = 0;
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
