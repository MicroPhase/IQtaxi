#ifndef SDR_API_U230_RX_STREAMER_HPP
#define SDR_API_U230_RX_STREAMER_HPP

#include "DataStream.hpp"
#include <cstdint>
#include <optional>

namespace sdr { namespace api {

struct U230RxTimebase {
    std::optional<uint32_t> epoch; // FPGA time epoch, when the time CSR is available.
    bool rate_valid = false;      // Explicit FPGA time load at this sample rate.
};

struct U230RxMetadata {
    uint64_t first_tick = 0;      // Per-channel tick, including any packet offset.
    uint32_t sample_rate_hz = 0;  // Rate of the returned samples, even if unanchored.
    U230RxTimebase timebase;
    uint64_t session_generation = 0; // Local to this streamer. Changes on hardware restart.
    size_t fragment_offset = 0;
    bool more_fragments = false;
};

// Optional side interface on Device's U230 RX streamer. Legacy streaming
// methods retain their ABI and behavior. Metadata is empty on a zero read,
// including an RX_FIFO_FLAG_DISCONTINUITY_BEFORE notification.
class API_EXPORT U230RxStreamer {
public:
    virtual ~U230RxStreamer() = default;
    virtual size_t recv_with_metadata(void* const* buffers, size_t samples, int& flags,
                                      U230RxMetadata& metadata, long timeout_us,
                                      bool one_packet = false) = 0;
};

inline U230RxStreamer* queryU230RxStreamer(rx_streamer& stream) noexcept
{
    return dynamic_cast<U230RxStreamer*>(&stream);
}

// Separate optional interface so the RX metadata ABI is unchanged.
class API_EXPORT U230RealtimeRx {
public:
    virtual ~U230RealtimeRx() = default;
    // Opt in before START. Timed RX uses short batches subject to STOP capacity.
    virtual void enable_realtime_rx() = 0;
};

class API_EXPORT U230RxTimedStart {
public:
    virtual ~U230RxTimedStart() = default;
    // Arm continuous capture for a future FPGA sample tick in the active timebase.
    virtual void start_at(uint64_t tick) = 0;
};

inline U230RxTimedStart* queryU230RxTimedStart(rx_streamer& stream) noexcept
{
    return dynamic_cast<U230RxTimedStart*>(&stream);
}

}} // namespace sdr::api
#endif
