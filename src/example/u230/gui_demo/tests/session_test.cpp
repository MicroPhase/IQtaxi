#include "session.hpp"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

using namespace u230::gui;
using namespace std::chrono_literals;

void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

template<class Predicate>
State await(Session& g, Predicate done) {
    const auto end = std::chrono::steady_clock::now() + 5s;
    do {
        const auto s = g.state();
        if (!s.busy && !s.error.empty()) throw std::runtime_error(s.error);
        if (!s.busy && done(s)) return s;
        std::this_thread::sleep_for(5ms);
    } while (std::chrono::steady_clock::now() < end);
    throw std::runtime_error("session/snapshot deadline");
}

void check_board_reconfigure()
{
    Session session(false);
    auto rf = default_rf();
    rf.rx_lo_hz = rf.tx_lo_hz = 1850000000;
    rf.sample_rate_hz = 61440000;
    check(session.submit(Action::connect, rf), "connect command rejected");
    await(session, [](const auto& s) { return s.connected; });
    check(session.submit(Action::start_tx_muted), "muted duplex start rejected");
    auto state = await(session, [](const auto& s) { return s.rx && s.tx && s.rx_frame && s.tx_frame; });
    const auto apply = [&](const Rf& requested) {
        std::cout << "Apply rate=" << requested.sample_rate_hz << " rx_bw=" << requested.rx_bandwidth_hz
                  << " tx_bw=" << requested.tx_bandwidth_hz << std::endl;
        const auto before = state;
        check(session.submit(Action::apply, requested), "RF settings command rejected");
        state = await(session, [&](const auto& s) {
            return s.rx && s.tx && s.rx_frame && s.tx_frame && s.rx_count > before.rx_count &&
                   s.tx_count > before.tx_count && s.rx_generation == before.rx_generation + 1 &&
                   s.tx_generation == before.tx_generation + 1;
        });
        check(state.rf_known && !state.applied.tx_enabled, "RF TX no longer muted");
        check(state.applied.sample_rate_hz == requested.sample_rate_hz &&
              state.applied.rx_bandwidth_hz == requested.rx_bandwidth_hz &&
              state.applied.tx_bandwidth_hz == requested.tx_bandwidth_hz &&
              state.rx_frame->rf.sample_rate_hz == requested.sample_rate_hz &&
              state.tx_frame->rf.sample_rate_hz == requested.sample_rate_hz,
              "RF settings or stream rate readback mismatch");
        std::cout << "PASS duplex settled and resumed" << std::endl;
    };
    rf = state.applied;
    rf.rx_bandwidth_hz = 10000000;
    apply(rf);
    rf.tx_bandwidth_hz = 10000000;
    apply(rf);
    rf.sample_rate_hz = 30720000;
    apply(rf);
    rf.sample_rate_hz = 61440000;
    apply(rf);
    check(session.submit(Action::stop_tx), "TX stop rejected");
    await(session, [](const auto& s) { return !s.tx && s.playback && s.played_count == s.tx_count; });
    check(session.submit(Action::disconnect), "disconnect rejected");
    await(session, [](const auto& s) { return !s.connected; });
}

int main(int argc, char** argv) try {
    if (argc == 2 && std::string(argv[1]) == "--board-reconfigure") {
        check_board_reconfigure();
        return 0;
    }
    const bool board = argc == 2 && std::string(argv[1]) == "--board-muted";
    Session session(!board);
    check(session.state().mock == !board, "backend selection");
    const auto submit = [&](Action action) { check(session.submit(action), "command rejected"); };
    submit(Action::connect);
    auto s = await(session, [](const auto& v) { return v.connected; });
    check(s.rf_known && !s.applied.tx_enabled, "unexpected RF TX enabled on connect");
    submit(Action::start_rx);
    s = await(session, [](const auto& v) { return v.rx && v.rx_frame && v.rx_count; });
    submit(board ? Action::start_tx_muted : Action::start_tx);
    s = await(session, [](const auto& v) { return v.rx && v.tx && v.tx_frame && v.tx_count; });
    check(s.applied.tx_enabled != board, "unexpected RF TX readback");
    check(!s.playback, "host acceptance shown as playback");
    const auto rx_generation = s.rx_generation;
    const auto tx_generation = s.tx_generation;
    ToneSettings tones;
    auto prev_rx = s.rx_count;
    auto prev_tx = s.tx_count;
    for (unsigned mask : {2, 0, 1, 3}) {
        tones.enabled = {bool(mask & 1), bool(mask & 2)};
        check(session.set_tones(tones), "tone update rejected");
        s = await(session, [&](const auto& v) {
            return v.rx && v.tx && v.rx_count > prev_rx && v.tx_count > prev_tx &&
                   v.tx_frame && v.tx_frame->tones.enabled == tones.enabled;
        });
        check(s.rx_generation == rx_generation && s.tx_generation == tx_generation, "mute restarted streaming");
        prev_rx = s.rx_count;
        prev_tx = s.tx_count;
        for (unsigned ch = 0; ch < 2; ++ch) {
            const auto& iq = s.tx_frame->iq[ch];
            const auto active = std::any_of(iq.begin(), iq.end(), [](float f) { return f != 0; });
            check(active == tones.enabled[ch], "mute does not match submitted IQ");
        }
    }
    {
        auto levels = s.applied;
        levels.rx_gain_db[0] = 30;
        levels.tx_attenuation_mdB[1] = 64750;
        check(session.submit(Action::rx_gain, levels, 0), "RX live gain rejected");
        await(session, [&](const auto& v) { return v.applied.rx_gain_db[0] == 30; });
        check(session.submit(Action::tx_attenuation, levels, 1), "TX live attenuation rejected");
        s = await(session, [&](const auto& v) { return v.applied.tx_attenuation_mdB[1] == 64750; });
        check(s.rx_generation == rx_generation && s.tx_generation == tx_generation, "levels restarted streaming");
    }

    {
        auto tuning = s.applied;
        tuning.rx_lo_hz += 3000000;
        tuning.tx_lo_hz += 3000000;
        tuning.tx_enabled = board; // Tuning must never change the RF enable switch.
        check(session.submit(Action::apply, tuning), "duplex LO command rejected");
        s = await(session, [&](const auto& v) {
            return v.rx && v.tx && v.rx_frame && v.rx_frame->rf.rx_lo_hz == tuning.rx_lo_hz &&
                   v.rx_frame->rf.tx_lo_hz == tuning.tx_lo_hz && v.tx_count > prev_tx;
        });
        check(s.rf_known && s.applied.tx_enabled != board, "LO tuning changed RF enable");
        check(s.rx_generation == rx_generation && s.tx_generation == tx_generation,
              "same-band small tuning restarted streams");

        auto invalid = s.applied;
        invalid.rx_bandwidth_hz = 0;
        check(session.submit(Action::apply, invalid), "invalid request not queued");
        const auto end = std::chrono::steady_clock::now() + 5s;
        while (session.state().busy && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(5ms);
        s = session.state();
        check(!s.busy && !s.error.empty() && s.rx && s.tx && s.applied.rx_bandwidth_hz != 0,
              "invalid request disturbed duplex");
        check(s.rx_generation == rx_generation && s.tx_generation == tx_generation,
              "invalid request restarted streams");

        tuning = s.applied;
        tuning.sample_rate_hz = 7680000;
        tuning.rx_bandwidth_hz = tuning.tx_bandwidth_hz = 5000000;
        prev_rx = s.rx_count;
        prev_tx = s.tx_count;
        check(session.submit(Action::apply, tuning), "duplex clock/filter command rejected");
        s = await(session, [&](const auto& v) {
            return v.rx && v.tx && v.rx_frame && v.tx_frame &&
                   v.rx_frame->rf.sample_rate_hz == tuning.sample_rate_hz &&
                   v.tx_frame->rf.sample_rate_hz == tuning.sample_rate_hz &&
                   v.rx_count > prev_rx && v.tx_count > prev_tx;
        });
        check(s.applied.rx_bandwidth_hz == 5000000 && s.applied.tx_bandwidth_hz == 5000000,
              "bandwidth readback not propagated");
        check(s.rf_known && s.applied.tx_enabled != board, "clock/filter tuning changed RF enable");
        check(s.rx_generation == rx_generation + 1 && s.tx_generation == tx_generation + 1,
              "clock/filter tuning did not record the restart");
    }
    if (board) {
        // Exercise IQTAXI's internal calibration restart independently from
        // the GUI's known rate/filter boundary; hardware RF TX stays disabled.
        auto tuning = s.applied;
        tuning.rx_lo_hz = 1200000000;
        tuning.tx_lo_hz = 1850000000;
        const auto rx_gen = s.rx_generation, tx_gen = s.tx_generation;
        const auto previous_tx = s.tx_count;
        check(session.submit(Action::apply, tuning), "calibration tuning command rejected");
        s = await(session, [&](const auto& v) {
            return v.rx && v.tx && v.rx_frame && v.rx_frame->rf.rx_lo_hz == tuning.rx_lo_hz &&
                   v.tx_count > previous_tx;
        });
        check(!s.applied.tx_enabled, "calibration tuning enabled RF TX");
        check(s.rx_generation == rx_gen + 1 && s.tx_generation == tx_gen + 1,
              "internal IQTAXI restart was not reported");
        std::cout << "BOARD live LO, dedicated levels, 7.68 MS/s + 5 MHz filters, cross-band calibration passed; RX gaps="
                  << s.rx_gaps << "; RX generation=" << s.rx_generation << "; TX generation=" << s.tx_generation << '\n';
    }
    submit(Action::stop_tx);
    s = await(session, [](const auto& v) { return !v.tx && v.rx && v.playback.has_value(); });
    check(s.rf_known && !s.applied.tx_enabled, "RF TX not muted after stop");
    check(s.played_count == s.tx_count && s.tx_count > 0, "cumulative playback count mismatch");
    check(s.playback->samples_per_channel < s.played_count, "last segment incorrectly carries pre-tune ticks");
    if (!board) {
        submit(Action::stop_rx);
        await(session, [](const auto& v) { return !v.rx; });
        submit(Action::start_tx);
        await(session, [](const auto& v) { return v.tx && v.tx_frame; });
        check(session.state().rx, "starting TX without RX did not enter 2R2T");
        const auto wait_for_failure = [&] {
            const auto end = std::chrono::steady_clock::now() + 5s;
            do {
                const auto state = session.state();
                if (!state.busy && !state.error.empty() && !state.rx && !state.tx) return state;
                std::this_thread::sleep_for(5ms);
            } while (std::chrono::steady_clock::now() < end);
            throw std::runtime_error("RX failure did not settle");
        };
        check(session.inject_mock_rx_failure(true), "RX failure injection rejected");
        auto failed = wait_for_failure();
        check(failed.connected && failed.rf_known && !failed.applied.tx_enabled && !failed.notice.empty(),
              "recoverable RX failure did not leave the session ready for restart");
        check(!failed.rx_frame && !failed.tx_frame && failed.error.find("Injected RX failure") != std::string::npos,
              "first RX error or stale frame handling is wrong");
        submit(Action::start_rx);
        await(session, [](const auto& v) { return v.rx && v.rx_frame && v.rx_count; });
        check(session.inject_mock_rx_failure(false), "unrecoverable RX failure injection rejected");
        failed = wait_for_failure();
        check(!failed.connected && !failed.rf_known && failed.error.find("Injected RX failure") != std::string::npos,
              "unrecoverable RX failure left a connected session or hid the first error");
        submit(Action::connect);
        await(session, [](const auto& v) { return v.connected; });
    }
    submit(Action::disconnect);
    await(session, [](const auto& v) { return !v.connected; });
    std::cout << "PASS " << (board ? "board with RF TX disabled" : "mock")
              << " 2R2T; per-lane zeros without stream restart; played=" << s.tx_count << " samples/channel\n";
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
