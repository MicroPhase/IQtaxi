#include "U230/u230_rx_streamer.hpp"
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

int main()
try {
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
            ready();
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
