#include "U230/u230_rx_streamer.hpp"
#include "sdr/api/U230RxStreamer.hpp"
#include "U230/u230_iq_protocol.hpp"
#include <array>
#include <atomic>
#include <future>
#include <iostream>
#include <stdexcept>

using namespace sdr::driver;
using namespace sdr::api;
using namespace std::chrono_literals;

static void check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

static std::array<uint8_t,4096> packet(uint8_t mask, uint64_t tick)
{
    std::array<uint8_t,4096> bytes{};
    u230::encode_iq_header(bytes.data(), false, {4096,0xa0,0,tick});
    for (unsigned pos = 16; pos < bytes.size(); pos += 4) {
        const bool second = mask == 2 || (mask == 3 && (pos - 16) % 8 == 4);
        u230::encode_sc16(bytes.data() + pos, false, second ? -2048 : 1024, second ? 2 : -1);
    }
    return bytes;
}

// Distinct I/Q values in each channel and time instant detect lane swaps.
// Odd reads exercise the scalar tail and restart conversion at an odd offset.
static void check_dual_cf32()
{
    constexpr unsigned frames_per_packet = 510;
    constexpr uint64_t first_tick = 0x200000001ULL;
    std::array<std::array<uint8_t,4096>,2> packets{};
    const auto value = [](unsigned frame, unsigned channel, unsigned component) {
        const int16_t magnitude = int16_t(1 + frame + 31 * channel + 11 * component);
        return int16_t((frame + channel + component) % 2 ? -magnitude : magnitude);
    };
    for (unsigned p = 0; p < packets.size(); ++p) {
        u230::encode_iq_header(packets[p].data(), false,
                              {4096, 0xa0, uint16_t(p), first_tick + frames_per_packet * p});
        for (unsigned n = 0; n < frames_per_packet; ++n) {
            const auto frame = p * frames_per_packet + n;
            for (unsigned c = 0; c < 2; ++c)
                u230::encode_sc16(packets[p].data() + 16 + 8 * n + 4 * c, false,
                                  value(frame, c, 0), value(frame, c, 1));
        }
    }
    u230_rx_streamer stream([&](const auto&, const auto& stop, const auto& consume, const auto& ready) {
        for (const auto& bytes : packets) consume(bytes.data(), bytes.size());
        ready({});
        while (!stop()) std::this_thread::sleep_for(1ms);
    }, [] { return 61440000u; }, true, packets.size());
    stream.set_rx_enable_chan(3);
    stream.set_sample_format(MICRORF_FORMAT_FLOAT32);
    stream._start();
    std::array<std::array<float, 2 * frames_per_packet + 1>, 2> outputs{};
    void* buffers[]{outputs[0].data() + 1, outputs[1].data() + 1};
    unsigned offset = 0;
    for (const unsigned count : {3u, 509u, 507u, 1u}) {
        int flags = 0;
        uint64_t tick = 0;
        check(stream.recv_from_fifo_ticks(buffers, count, flags, tick, 500000) == count &&
              flags == 0 && tick == first_tick + offset, "2R CF32 partial read metadata");
        for (unsigned c = 0; c < 2; ++c)
            for (unsigned n = 0; n < count; ++n)
                for (unsigned k = 0; k < 2; ++k)
                    check(outputs[c][1 + 2 * n + k] == value(offset + n, c, k) / 2048.f,
                          "2R CF32 I/Q sample mismatch");
        offset += count;
    }
    stream._stop();
}

static void check_session_metadata()
{
    constexpr uint64_t tick = 0x200000040ULL;
    const auto bytes = packet(1, tick);
    const auto recovered = packet(1, tick + 2040);
    std::atomic<bool> resume{false};
    uint32_t rate = 4000000;
    bool anchored = true;
    u230_rx_streamer stream([&](const auto&, const auto& stop, const auto& consume, const auto& ready) {
        consume(bytes.data(), bytes.size());
        if (rate == 4000000) consume(bytes.data(), bytes.size()); // The second packet is dropped.
        ready(U230RxTimebase{43, anchored});
        if (rate == 4000000) {
            while (!stop() && !resume) std::this_thread::sleep_for(1ms);
            if (!stop()) consume(recovered.data(), recovered.size());
        }
        while (!stop()) std::this_thread::sleep_for(1ms);
    }, [&] { return rate; }, true, 1);
    auto* rx = queryU230RxStreamer(stream);
    check(rx, "optional U230 RX metadata API is missing");
    std::array<int16_t, 2040> samples{};
    void* buffers[]{samples.data()};
    U230RxMetadata md;
    int flags = 0;
    const auto read = [&](size_t count, bool one_packet = false) {
        return rx->recv_with_metadata(buffers, count, flags, md, 500000, one_packet);
    };
    stream._start();
    check(read(3, true) == 3 && md.first_tick == tick && md.sample_rate_hz == rate &&
          md.timebase.epoch == 43 && md.timebase.rate_valid && !md.fragment_offset && md.more_fragments,
          "initial fragment has wrong timebase or offset");
    const auto generation = md.session_generation;
    check(read(1020, true) == 1017 && md.first_tick == tick + 3 && md.fragment_offset == 3 &&
          !md.more_fragments && md.session_generation == generation, "second fragment lost its session");
    resume = true;
    check(read(1) == 0 && flags == RX_FIFO_FLAG_DISCONTINUITY_BEFORE && !md.timebase.epoch,
          "overflow gap returned sample metadata");
    check(read(1) == 1 && md.first_tick == tick + 2040 && md.timebase.rate_valid &&
          md.session_generation == generation, "overflow discarded the active timebase");
    stream._stop();
    rate = 7680000;
    anchored = false;
    stream.start_after_reconfigure();
    check(read(1) == 0 && flags == RX_FIFO_FLAG_DISCONTINUITY_BEFORE && !md.sample_rate_hz,
          "empty gap notification retained old metadata");
    check(read(1) == 1 && md.first_tick == tick && md.sample_rate_hz == rate &&
          md.timebase.epoch == 43 && !md.timebase.rate_valid && md.session_generation != generation,
          "rate change mislabeled samples with the old timebase");
    stream._stop();
    anchored = true;
    stream._start();
    check(read(1) == 1 && md.timebase.rate_valid && !flags, "restart lost the newly anchored timebase");
    stream._stop();
}

int main()
try {
    // A synchronous consumer must be able to see its first subframe before
    // the next one ends, including rounding up to complete DMA blocks.
    u230_rx_streamer live([](const auto& options, const auto& stop, const auto&, const auto& ready) {
        check(options.timed_start && options.start_tick == 384000, "lost scheduled RX tick");
        const auto block = options.packets_per_dma * 1020;
        check(block >= 3840, "RX splits a subframe into multiple DMA submissions");
        check(block && ((3840 + block - 1) / block) * block < 7680,
              "first RX subframe held for at least two milliseconds");
        ready({1,true});
        while (!stop()) std::this_thread::sleep_for(1ms);
    }, [] { return 3840000u; }, true, 16);
    live.set_rx_enable_chan(1);
    live.enable_realtime_rx();
    live.start_at(384000);
    live._stop();
    check_dual_cf32();
    check_session_metadata();
    constexpr uint64_t first = 0x1fffffffcULL;
    for (uint8_t mask : {1,2,3}) {
        const unsigned mtu = mask == 3 ? 510 : 1020;
        const auto a = packet(mask, first);
        const auto b = packet(mask, first + mtu);
        const auto c = packet(mask, first + 2 * mtu);
        const auto d = packet(mask, first + 3 * mtu);
        std::atomic<bool> resume{false};
        int starts = 0;
        u230_rx_streamer stream([&](const auto& options, const auto& stop, const auto& consume, const auto& ready) {
            check(options.channel_mask == mask && options.sample_rate_hz == 4000000 &&
                  !options.packet_count && !options.timed_start, "wrong native options");
            const auto attempt = ++starts;
            if (attempt == 3) throw std::runtime_error("mock setup failure");
            if (attempt == 1) {
                consume(a.data(), a.size());
                consume(b.data(), b.size());
                consume(c.data(), c.size()); // bounded queue drops this packet
            }
            ready({});
            while (!stop() && !resume) std::this_thread::sleep_for(1ms);
            if (!stop()) consume(d.data(), d.size());
            while (!stop()) std::this_thread::sleep_for(1ms);
        }, [] { return 4000000u; }, true, 2);
        stream.set_rx_enable_chan(mask);
        check(stream.get_request_num_samps() == mtu, "wrong channel MTU");
        stream.set_sample_format(MICRORF_FORMAT_FLOAT32);
        stream._start();
        std::vector<float> x(2 * (mtu + 8)), y(x.size());
        void* buffers[]{x.data(), y.data()};
        uint64_t tick = 0;
        int flags = 0;
        const auto read = [&](size_t count, long timeout = 500000) {
            return stream.recv_from_fifo_ticks(buffers, count, flags, tick, timeout);
        };
        check(read(mtu - 2) == mtu - 2 && tick == first && flags == 0, "first native tick/count");
        check(x[0] == (mask == 2 ? -1.f : .5f), "wrong physical channel or CF32 scale");
        if (mask == 3) check(y[0] == -1.f && y[1] == 2.f / 2048, "wrong second channel I/Q");
        check(read(8) == 8 && tick == first + mtu - 2 && flags == 0, "cross-packet read lost tick");
        check(read(mtu) == mtu - 6 && tick == first + mtu + 6, "partial read lost remainder");
        check(read(1, 2000) == 0 && !flags, "timeout should have no flags");
        resume = true;
        check(read(1) == 0 && flags == RX_FIFO_FLAG_DISCONTINUITY_BEFORE, "missing overflow event");
        check(read(mtu) == mtu && tick == first + 3 * mtu && !flags, "overflow lost next good samples");
        auto waiter = std::async(std::launch::async, [&] { return read(1, 5000000); });
        std::this_thread::sleep_for(10ms);
        stream._stop();
        check(waiter.wait_for(500ms) == std::future_status::ready && waiter.get() == 0,
              "stop failed to wake blocked read");
        resume = false;
        stream._start();
        check(read(1, 2000) == 0 && !flags, "stale queue on restart");
        stream._stop();
        bool failed = false;
        try { stream._start(); }
        catch (const std::runtime_error& e) { failed = std::string(e.what()) == "mock setup failure"; }
        check(failed, "setup failure did not reach app");
        stream._start();
        stream._stop();
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
