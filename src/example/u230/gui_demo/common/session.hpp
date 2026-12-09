#pragma once

#include "signal.hpp"
#include "sdr/api/U230Ad9361.hpp"
#include "sdr/api/U230TxStream.hpp"
#include <memory>
#include <string>

namespace u230::gui {
using Rf = sdr::api::U230RfConfiguration;
Rf default_rf();

struct Frame {
    Samples iq;
    std::array<Spectrum, 2> fft;
    ToneSettings tones;
    Rf rf;
    uint64_t first_tick = 0, rf_revision = 0;
};

struct State {
    bool mock = false, busy = false, connected = false, rf_known = false, rx = false, tx = false;
    bool reconfiguring = false;
    Rf applied = default_rf();
    uint64_t rx_count = 0, tx_count = 0, rx_gaps = 0, rx_waits = 0, tx_waits = 0;
    uint64_t rx_generation = 0, tx_generation = 0, played_count = 0;
    std::optional<sdr::api::U230TxStreamReport> playback;
    std::shared_ptr<const Frame> rx_frame, tx_frame;
    std::string status = "Disconnected", notice, error;
};

enum class Action { connect, disconnect, apply, start_rx, stop_rx, start_tx, stop_tx, start_tx_muted, rx_gain, tx_attenuation };

class Session {
public:
    explicit Session(bool demo);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // At most one command may be pending. This does not block on device I/O.
    bool submit(Action action, const Rf& rf = default_rf(), unsigned channel = 0);
    bool set_tones(const ToneSettings& tones);
    bool inject_mock_rx_failure(bool recoverable);
    State state() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace u230::gui
