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

int main()
try {
    std::atomic<unsigned> starts{0};
    for (uint8_t mask : {1, 2, 3}) {
        const unsigned channels = mask == 3 ? 2 : 1;
        const unsigned mtu = 1020 / channels;
        u230_tx_streamer tx([&](const auto& options, const auto& source) {
            ++starts;
            check(options.channel_mask == mask && !options.packet_count &&
                  options.sample_rate_hz == 4000000, "wrong hardware session options");
            U230TxStreamReport report;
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
        rejects<std::invalid_argument>([&] { tx.send(buffers, mtu - 1, tick, MICRORF_FORMAT_INT16); });
        tx_packet_metadata metadata;
        metadata.has_time = true;
        rejects<std::invalid_argument>([&] { tx.send_with_metadata(buffers, mtu, tick, MICRORF_FORMAT_INT16, metadata); });
        for (unsigned i = 0; i < 3; ++i)
            check(tx.send(buffers, mtu, tick, MICRORF_FORMAT_INT16) == mtu, "short application write");
        tx.set_stream_tx_stop();
        check(tx.playback_report().packets == 3, "STOP dropped complete packets");
    }
    check(starts == 3, "empty stream touched hardware");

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
