#include "U230/u230_tx_streamer.hpp"
#include "U230/u230_iq_protocol.hpp"
#include "sdr/api/Device.hpp"
#include <array>
#include <atomic>
#include <future>
#include <iostream>
#include <stdexcept>

using namespace sdr::api;
using namespace sdr::driver;
using namespace std::chrono_literals;

static void check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

template<class Exception, class Function> static void rejects(Function call)
{
    try { call(); } catch (const Exception&) { return; }
    throw std::runtime_error("expected rejection");
}

static void check_realtime_launch()
{
    // No second subframe or EOB: the first must suffice for a DMA launch.
    std::promise<void> submitted;
    auto ready = submitted.get_future();
    u230_tx_streamer live([&](const auto& options, const auto& source) {
        check(options.packets_per_dma == 3840 / 1020, "TX must batch the full packets of one subframe");
        U230TxStreamReport report;
        report.first_tick = options.first_tick;
        std::array<uint8_t,4080> payload{};
        while (source(payload.data(), payload.size(), report.samples_per_channel)) {
            report.samples_per_channel += 1020;
            if (++report.packets == options.packets_per_dma) submitted.set_value();
        }
        return report;
    }, [] { return 3840000u; }, true, 128, 64);
    live.set_channel_mask(1);
    live.enable_realtime_tx();
    check(!live.running(), "realtime setup owns a stream before START");
    rejects<std::invalid_argument>([&] { live.set_start_tick(0); });
    live.set_start_tick(399360);
    live.set_stream_tx_start();
    check(live.timed_sample_rate_hz()==3840000, "missing active timebase");
    rejects<std::logic_error>([&] { live.enable_realtime_tx(); });
    std::array<float,7680> frame{};
    const void* iq[]{frame.data()};
    tx_packet_metadata md{};
    md.flags_valid = md.has_time = md.start_of_burst = true;
    md.timestamp = 399360;
    check(live.send_for_with_metadata({iq,1},3840,MICRORF_FORMAT_FLOAT32,md,10ms)==3840, "short TX subframe");
    const bool launched = ready.wait_for(100ms)==std::future_status::ready;
    live.set_stream_tx_stop();
    check(!live.timed_sample_rate_hz(), "stale timebase after stop");
    check(launched, "timed TX needs additional subframes before first DMA");
    check(live.playback_report().first_tick==399360 && live.total_played_samples()==4080,
          "timed stream changed target or padded before STOP");
    live.enable_realtime_tx();
    live.set_stream_tx_stop();
    check(!live.running(), "unused realtime worker did not retire");
    u230_tx_streamer failed([](const auto&,const auto&) -> U230TxStreamReport {
        throw std::runtime_error("late launch");
    }, [] {return 3840000u;}, true, 8, 4);
    failed.enable_realtime_tx();
    failed.set_channel_mask(1);
    failed.set_start_tick(399360);
    failed.set_stream_tx_start();
    failed.send_for_with_metadata({iq,1},3840,MICRORF_FORMAT_FLOAT32,md,10ms);
    rejects<std::runtime_error>([&]{ failed.set_stream_tx_stop(); });
    rejects<std::runtime_error>([&]{ (void)failed.timed_sample_rate_hz(); });
}

int main()
try {
    check_realtime_launch();
    std::atomic<unsigned> starts{0};
    std::atomic<uint64_t> expected_first_tick{0};
    for (uint8_t mask : {1, 2, 3}) {
        const unsigned channels = mask == 3 ? 2 : 1;
        const unsigned mtu = 1020 / channels;
        u230_tx_streamer tx([&](const auto& options, const auto& source) {
            ++starts;
            check(options.channel_mask == mask && !options.packet_count &&
                  options.sample_rate_hz == 4000000 &&
                  options.packets_per_dma == 16 &&
                  options.first_tick == expected_first_tick.load(), "wrong hardware session options");
            U230TxStreamReport report;
            report.first_tick = options.first_tick;
            std::array<uint8_t, 4080> payload{};
            while (source(payload.data(), payload.size(), report.samples_per_channel)) {
                int16_t i, q;
                for (unsigned t = 0; t < mtu; ++t) {
                    u230::decode_sc16(payload.data() + 4 * t * channels, true, i, q);
                    check(i == t && q == -1000, "wrong SC16 data or lane order");
                    if (channels == 2) {
                        u230::decode_sc16(payload.data() + 4 * (t * channels + 1), true, i, q);
                        check(i == -3000 && q == 4000, "wrong second channel");
                    }
                }
                ++report.packets;
                report.samples_per_channel += mtu;
            }
            return report;
        }, [] { return 4000000u; }, true, 4, 4);
        tx.set_channel_mask(mask);
        check(tx.get_max_num_samps() == mtu && tx.get_num_channels() == channels, "wrong MTU");
        expected_first_tick = 0;
        tx.set_stream_tx_start();
        tx.set_stream_tx_stop();
        check(tx.playback_report().packets == 0, "empty stream played samples");
        tx.set_stream_tx_start();
        std::vector<int16_t> a(2 * mtu), b(2 * mtu);
        for (unsigned i = 0; i < mtu; ++i) {
            a[2 * i] = i; a[2 * i + 1] = -1000;
            b[2 * i] = -3000; b[2 * i + 1] = 4000;
        }
        const void* bufs[]{a.data(), b.data()};
        tx_streamer::buffs_type buffers(bufs, channels);
        uint64_t tick = 0;
        check(tx.send(buffers, 7, tick, MICRORF_FORMAT_INT16) == 7,
              "partial application write was not buffered");
        const void* tail[]{a.data() + 14, b.data() + 14};
        check(tx.send(tx_streamer::buffs_type(tail, channels), mtu - 7, tick,
                      MICRORF_FORMAT_INT16) == mtu - 7,
              "partial application writes did not complete a hardware packet");
        for (unsigned i = 0; i < 3; ++i)
            check(tx.send(buffers, mtu, tick, MICRORF_FORMAT_INT16) == mtu, "short application write");
        tx.set_stream_tx_stop();
        check(tx.playback_report().packets == 4, "STOP dropped assembled packets");

        const uint64_t first_tick = 900000 + mask * 10000;
        expected_first_tick = first_tick;
        tx.set_start_tick(first_tick);
        tx.set_stream_tx_start();
        tx_packet_metadata metadata;
        metadata.flags_valid = true;
        metadata.has_time = true;
        metadata.start_of_burst = true;
        metadata.timestamp = first_tick + 1;
        rejects<std::invalid_argument>([&] {
            tx.send_for_with_metadata(buffers, mtu, MICRORF_FORMAT_INT16, metadata, 1ms);
        });
        metadata.timestamp = first_tick;
        check(tx.send_for_with_metadata(buffers, 7, MICRORF_FORMAT_INT16, metadata, 1ms) == 7,
              "timed first fragment was not queued");
        metadata.start_of_burst = false;
        metadata.timestamp = first_tick + 7;
        check(tx.send_for_with_metadata(tx_streamer::buffs_type(tail, channels), mtu - 7,
                                        MICRORF_FORMAT_INT16, metadata, 1ms) == mtu - 7,
              "contiguous timed fragment did not complete its packet");
        metadata.timestamp = first_tick + mtu + 1;
        rejects<std::invalid_argument>([&] {
            tx.send_with_metadata(buffers, mtu, tick, MICRORF_FORMAT_INT16, metadata);
        });
        metadata.timestamp = first_tick + mtu;
        check(tx.send_with_metadata(buffers, mtu, tick, MICRORF_FORMAT_INT16, metadata) == mtu,
              "contiguous timed packet was not queued");
        metadata.timestamp = first_tick + 2 * mtu;
        metadata.end_of_burst = true;
        check(tx.send_with_metadata(buffers, mtu, tick, MICRORF_FORMAT_INT16, metadata) == mtu,
              "timed EOB packet was not queued");
        tx.set_stream_tx_stop();
        check(tx.playback_report().packets == 3 &&
              tx.playback_report().first_tick == first_tick,
              "timed burst did not drain at its requested first tick");
    }
    check(starts == 6, "empty stream touched hardware or a nonempty stream was skipped");

    bool checked_padding = false;
    u230_tx_streamer eob([&](const auto&, const auto& source) {
        std::array<uint8_t, 4080> payload{};
        U230TxStreamReport report;
        while (source(payload.data(), payload.size(), report.samples_per_channel)) {
            int16_t i, q;
            for (unsigned t = 0; t < 510; ++t) {
                u230::decode_sc16(payload.data() + 8 * t, true, i, q);
                if (t < 3) check(i == int(t) && q == -1000, "EOB changed buffered IQ data");
                else check(i == 0 && q == 0, "EOB padding was not zero");
            }
            checked_padding = true;
            ++report.packets;
            report.samples_per_channel += 510;
        }
        return report;
    }, [] { return 4000000u; }, true, 2, 2);
    eob.set_channel_mask(3);
    eob.set_stream_tx_start();
    std::vector<int16_t> eob_a(6), eob_b(6);
    for (unsigned i = 0; i < 3; ++i) {
        eob_a[2 * i] = i; eob_a[2 * i + 1] = -1000;
    }
    const void* eob_buffers[]{eob_a.data(), eob_b.data()};
    tx_streamer::buffs_type eob_refs(eob_buffers, 2);
    uint64_t eob_tick = 0;
    tx_packet_metadata eob_metadata;
    eob_metadata.flags_valid = true;
    eob_metadata.end_of_burst = true;
    check(eob.send_with_metadata(eob_refs, 3, eob_tick, MICRORF_FORMAT_INT16, eob_metadata) == 3,
          "short EOB write was not accepted");
    eob.set_stream_tx_stop();
    check(checked_padding && eob.playback_report().packets == 1 &&
          eob.playback_report().samples_per_channel == 510,
          "short EOB did not pad and drain one hardware packet");
    eob.set_stream_tx_start();
    check(eob.send(eob_refs, 3, eob_tick, MICRORF_FORMAT_INT16) == 3,
          "short STOP write was not accepted");
    eob.set_stream_tx_stop();
    check(eob.playback_report().packets == 1 &&
          eob.playback_report().samples_per_channel == 510,
          "short STOP did not pad and drain one hardware packet");

    std::promise<void> entered, release;
    auto released = release.get_future();
    u230_tx_streamer slow([&](const auto&, const auto& source) {
        entered.set_value();
        released.wait();
        std::array<uint8_t, 4080> payload{};
        U230TxStreamReport report;
        while (source(payload.data(), payload.size(), report.samples_per_channel)) {
            int16_t i, q;
            u230::decode_sc16(payload.data(), true, i, q);
            check(i == 32767 && q == -16383, "wrong CF32 TX conversion");
            ++report.packets;
            report.samples_per_channel += 510;
        }
        return report;
    }, [] { return 4000000u; }, true, 2, 2);
    expected_first_tick = 0;
    std::vector<float> values(1020);
    for (size_t i = 0; i < values.size(); i += 2) { values[i] = 1.5f; values[i + 1] = -.5f; }
    const void* bufs[]{values.data(), values.data()};
    tx_streamer::buffs_type buffers(bufs, 2);
    uint64_t tick = 0;
    slow.set_stream_tx_start();
    for (unsigned i = 0; i < 2; ++i) check(slow.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32) == 510, "queue write failed");
    entered.get_future().wait();
    check(!slow.send_nonblocking(buffers, 510, tick, MICRORF_FORMAT_FLOAT32), "queue overcommitted");
    const auto before_timeout = std::chrono::steady_clock::now();
    check(!slow.send_for(buffers, 510, MICRORF_FORMAT_FLOAT32, 5ms) &&
          std::chrono::steady_clock::now() - before_timeout >= 5ms,
          "timed write did not wait for back-pressure");
    auto sender = std::async(std::launch::async, [&] { return slow.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32); });
    const auto blocked = sender.wait_for(10ms) == std::future_status::timeout;
    auto stopper = std::async(std::launch::async, [&] { slow.set_stream_tx_stop(); });
    const auto unblocked = sender.wait_for(500ms) == std::future_status::ready;
    release.set_value();
    stopper.get();
    check(blocked && unblocked && !sender.get() && slow.playback_report().packets == 2,
          "STOP did not wake blocked writer and drain accepted data");
    std::promise<void> failed;
    bool inject_failure = true;
    u230_tx_streamer stalled([&](const auto&, const auto& source) {
        std::array<uint8_t, 4080> payload{};
        U230TxStreamReport report;
        try {
            while (source(payload.data(), payload.size(), report.samples_per_channel)) {
                ++report.packets;
                report.samples_per_channel += 510;
            }
        } catch (...) {
            failed.set_value();
            throw;
        }
        check(!inject_failure, "application starvation was presented as normal EOB");
        return report;
    }, [] { return 4000000u; }, true, 1, 1);
    stalled.set_stream_tx_start();
    check(stalled.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32) == 510, "initial write failed");
    failed.get_future().wait();
    rejects<std::runtime_error>([&] { stalled.set_stream_tx_stop(); });
    rejects<std::logic_error>([&] { (void)stalled.playback_report(); });
    inject_failure = false;
    stalled.set_stream_tx_start();
    check(stalled.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32) == 510, "reopen write failed");
    stalled.set_stream_tx_stop();
    check(stalled.playback_report().packets == 1, "reopen reused old TX packets");
    stalled.start_after_reconfigure();
    check(stalled.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32) == 510, "reconfigured write failed");
    stalled.set_stream_tx_stop();
    check(stalled.playback_report().samples_per_channel == 510 && stalled.total_played_samples() == 1020,
          "RF reconfiguration did not preserve a separate cumulative playback count");
    stalled.set_stream_tx_start();
    stalled.set_stream_tx_stop();
    check(stalled.total_played_samples() == 0, "explicit TX START retained previous playback count");
    std::cout << "U230 native TX packet streamer checks passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
