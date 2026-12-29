#include "U230/u230_rx_streamer.hpp"
#include "U230/u230_rx_dma_pump.hpp"
#include <deque>
#include "sdr/api/U230RxStreamer.hpp"
#include "U230/u230_iq_protocol.hpp"
#include <array>
#include <atomic>
#include <future>
#include <cstdlib>
#include <utility>
#include <iostream>
#include <stdexcept>
#ifdef __linux__
#include <sched.h>
#endif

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

// Exercise both single-channel masks, unaligned output, non-vector tails
// and an odd input offset across the 1020-sample packet boundary.
static void check_single_formats(uint8_t mask)
{
    constexpr uint64_t first = 0xffffffffULL - 3;
    std::array<uint8_t,8192> data{};
    const auto value = [](unsigned n) { return int16_t(int(n * 97 % 4096) - 2048); };
    for (unsigned p = 0; p < 2; ++p) {
        auto* packet = data.data() + p * 4096;
        u230::encode_iq_header(packet, false, {4096, 0xa0, uint16_t(p), first + p * 1020});
        for (unsigned i = 0; i < 1020; ++i) {
            const auto n = 1020 * p + i;
            u230::encode_sc16(packet + 16 + 4 * i, false, value(n), -1 - value(n));
        }
    }
    u230_rx_streamer stream([&](const auto&, const auto& stop, const auto& consume, const auto& ready) {
        consume(data.data(), data.size());
        ready({});
        while (!stop()) std::this_thread::sleep_for(1ms);
    }, [] { return 30720000u; }, true, 2);
    stream.set_rx_enable_chan(mask);
    stream.set_sample_format(MICRORF_FORMAT_FLOAT32);
    stream._start();
    unsigned pos = 0;
    for (unsigned count : {1u, 6u, 1020u, 1013u}) {
        std::array<float,2042> out{};
        out.fill(42.f);
        void* buffers[]{out.data() + 1};
        int flags = 0;
        uint64_t tick = 0;
        check(stream.recv_from_fifo_ticks(buffers, count, flags, tick, 500000) == count &&
              !flags && tick == first + pos, "1R CF32 tick/count");
        for (unsigned i = 0; i < count; ++i) {
            const auto v = value(pos + i);
            check(out[1 + 2*i] == v / 2048.f && out[2 + 2*i] == (-1 - v) / 2048.f, "1R CF32 I/Q");
        }
        check(out.front() == 42.f && out[1 + 2*count] == 42.f, "1R CF32 buffer overrun");
        pos += count;
    }
    stream._stop();

    stream.set_sample_format(MICRORF_FORMAT_INT16);
    stream._start();
    pos = 0;
    for (unsigned count : {1u, 6u, 1020u, 1013u}) {
        std::array<int16_t,2042> out{};
        out.fill(12345);
        void* buffers[]{out.data() + 1};
        int flags = 0;
        uint64_t tick = 0;
        check(stream.recv_from_fifo_ticks(buffers, count, flags, tick, 500000) == count &&
              !flags && tick == first + pos, "1R SC16 tick/count");
        for (unsigned i = 0; i < count; ++i) {
            const auto v = value(pos + i);
            check(out[1 + 2*i] == v && out[2 + 2*i] == -1 - v, "1R SC16 I/Q");
        }
        check(out.front() == 12345 && out[1 + 2*count] == 12345, "1R SC16 buffer overrun");
        pos += count;
    }
    stream._stop();
}

// Distinct I/Q values in each channel and time instant detect lane swaps.
// Odd reads exercise the scalar tail and restart conversion at an odd offset.
static void check_gap_in_dma()
{
    auto a=packet(3,100), b=packet(3,615);
    b[3]=u230::rx_gap_sid;
    std::array<uint8_t,8192> data{};
    std::copy(a.begin(),a.end(),data.begin());
    std::copy(b.begin(),b.end(),data.begin()+4096);
    u230_rx_streamer stream([&](const auto&,const auto& stop,const auto& consume,const auto& ready) {
        consume(data.data(),data.size());
        ready({});
        while(!stop()) std::this_thread::sleep_for(1ms);
    }, []{return 61440000u;},true,2);
    stream.set_rx_enable_chan(3);
    stream._start();
    std::array<float,2040> x{},y{};
    void* out[]{x.data(),y.data()};
    int flags=0;
    uint64_t tick=0;
    auto read=[&]{return stream.recv_from_fifo_ticks(out,1020,flags,tick,500000);};
    check(read()==510 && !flags && tick==100,"crossed RX overflow");
    check(!read() && flags==RX_FIFO_FLAG_DISCONTINUITY_BEFORE,"missing RX overflow");
    check(read()==510 && !flags && tick==615,"did not resume at physical tick");
    stream._stop();
}

template<typename T>
static void check_dual_format(uint32_t format)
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
    stream.set_sample_format(format);
    stream._start();
    std::array<std::array<T, 2 * frames_per_packet + 1>, 2> outputs{};
    void* buffers[]{outputs[0].data() + 1, outputs[1].data() + 1};
    unsigned offset = 0;
    for (const unsigned count : {3u, 509u, 507u, 1u}) {
        int flags = 0;
        uint64_t tick = 0;
        check(stream.recv_from_fifo_ticks(buffers, count, flags, tick, 500000) == count &&
              flags == 0 && tick == first_tick + offset, "2R partial read metadata");
        for (unsigned c = 0; c < 2; ++c)
            for (unsigned n = 0; n < count; ++n)
                for (unsigned k = 0; k < 2; ++k)
                    check(outputs[c][1 + 2 * n + k] == value(offset + n, c, k) /
                          (format == MICRORF_FORMAT_FLOAT32 ? 2048.f : 1.f), "2R I/Q sample mismatch");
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
    check(read(17) == 17 && !flags && md.first_tick == tick + 2041,
          "continuous fragment after overflow was marked as a second gap");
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

#ifndef _WIN32
// Run through the streamer and queued pump so the test observes the actual
// descriptor lengths, including the preposted ring and subsequent refills.
static void check_rx_boundaries(uint32_t rate, unsigned mask, unsigned cap, bool align, bool budget=false)
{
    if (budget)
        setenv("IQTAXI_U230_RT_RX_BATCH_US", "500", 1);
    else
        setenv("IQTAXI_U230_RT_RX_MAX_PACKETS", std::to_string(cap).c_str(), 1);
    setenv("IQTAXI_U230_RT_RX_ALIGN_MS", align ? "1" : "0", 1);
    const unsigned step = mask == 3 ? 510 : 1020;
    constexpr uint64_t first = 0xffffffffULL - 100;
    u230_rx_streamer rx([&](const auto& opts, const auto& stop, const auto& consume, const auto& ready) {
        if (budget) check(opts.packets_per_dma == cap, "wrong RX descriptor capacity");
        std::vector<std::vector<uint8_t>> buffers(16, std::vector<uint8_t>(4096 * cap));
        std::deque<u230::QueuedRxCompletion> pending;
        uint64_t samples = 0, frame = 1;
        unsigned seq = 0;
        bool draining = false;
        auto report = u230::run_rx_queued_pump(opts,
            [&](unsigned slot) { return buffers.at(slot).data(); },
            [&](unsigned slot, unsigned bytes) {
                check(bytes && bytes % 4096 == 0 && bytes <= cap*4096, "RX batch outside cap");
                if (!align) check(bytes == cap*4096, "fixed RX length changed");
                pending.push_back({slot,bytes,0});
            },
            [&] {
                auto item = pending.front();
                pending.pop_front();
                if (draining) return u230::QueuedRxCompletion{item.slot,0,-ECANCELED};
                for (unsigned i = 0; i < item.bytes; i += 4096) {
                    u230::encode_iq_header(buffers[item.slot].data()+i, false,
                        {4096,0xa0,uint16_t(seq++),first+samples});
                    samples += step;
                }
                if (samples >= frame * (rate/1000)) {
                    if (align) check(samples - frame*(rate/1000) < step,
                                     "RX delayed a complete subframe by at least one extra packet");
                    ++frame;
                }
                return item;
            }, [] {}, consume, [&] { return frame > 68; }, [&] { draining = true; });
        check(report.samples_per_channel == samples && report.last_tick == first+samples-1 &&
              pending.empty(), "RX alignment lost data across ring wrap or STOP");
        ready({});
        while (!stop()) std::this_thread::sleep_for(1ms);
    }, [=] { return rate; }, true);
    rx.set_rx_enable_chan(mask);
    rx.enable_realtime_rx();
    rx.start_at(first);
    rx._stop();
    unsetenv("IQTAXI_U230_RT_RX_ALIGN_MS");
    unsetenv("IQTAXI_U230_RT_RX_BATCH_US");
    unsetenv("IQTAXI_U230_RT_RX_MAX_PACKETS");
}

static void check_full_rate_dual()
{
    unsigned batch=0;
    u230_rx_streamer rx([&](const auto& opts,const auto& stopped,const auto& consume,const auto& ready){
        batch=opts.packets_per_dma;
        ready({});
        while(!stopped())std::this_thread::sleep_for(1ms);
    },[]{return 61440000u;},true,256);
    rx.set_rx_enable_chan(3);
    rx.enable_realtime_rx();
    auto run=[&](unsigned expected){
        rx.start_at(6144000);
        rx._stop();
        check(batch==expected,"full-rate dual batch mismatch");
    };
    run(121);
    setenv("IQTAXI_U230_RX_CONTINUITY","elastic",1);
    run(128);
    setenv("IQTAXI_U230_RT_RX_MAX_PACKETS","32",1);
    run(32);
    unsetenv("IQTAXI_U230_RT_RX_MAX_PACKETS");
    setenv("IQTAXI_U230_RT_RX_ALIGN_MS","1",1);
    run(121);
    unsetenv("IQTAXI_U230_RT_RX_ALIGN_MS");
    unsetenv("IQTAXI_U230_RX_CONTINUITY");
}

static void check_realtime_rx_batch()
{
    unsigned observed = 0;
    u230_rx_streamer rx([&](const auto& opts, const auto& stop, const auto&, const auto& ready) {
        observed = opts.packets_per_dma;
        ready({1,true});
        while (!stop()) std::this_thread::sleep_for(1ms);
    }, [] { return 23040000u; }, true, 16);
    rx.set_rx_enable_chan(1);
    rx.enable_realtime_rx();
    const char* key = "IQTAXI_U230_RT_RX_MAX_PACKETS";
    for (auto bad : {"0", "1", "33", "8x", "-2", "9999999999999", ""}) {
        setenv(key, bad, 1);
        try {
            rx.start_at(2304000);
            rx._stop();
            throw std::runtime_error("invalid RX cap accepted");
        } catch (const std::invalid_argument&) {}
    }
    for (auto [cap, expected] : {std::make_pair("8",8u), {"32",23u}, {"4",4u}}) {
        setenv(key, cap, 1);
        rx.start_at(2304000);
        rx._stop();
        check(observed == expected, "wrong RX batch");
    }
    unsetenv(key);
    const char* budget = "IQTAXI_U230_RT_RX_BATCH_US";
    setenv(budget, "500", 1);
    rx.start_at(2304000);
    rx._stop();
    check(observed == 12, "23.04 MS/s should hold at most 11 extra packets");
    setenv(key, "4", 1);
    rx.start_at(2304000);
    rx._stop();
    check(observed == 4, "budget cannot override explicit RX cap");
    unsetenv(key);
    for (auto bad : {"0", "1", "500us", "1001", "", "9999999999999"}) {
        setenv(budget, bad, 1);
        bool rejected = false;
        try { rx.start_at(2304000); rx._stop(); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "invalid or infeasible RX budget");
    }
    unsetenv(budget);
}
#endif

#ifdef __linux__
static void check_rx_worker_cpu()
{
    cpu_set_t original{}, after{};
    check(!sched_getaffinity(0,sizeof(original),&original),"read test CPU mask");
    const auto cpu = sched_getcpu();
    bool pinned = false;
    u230_rx_streamer rx([&](const auto&,const auto& stop,const auto&,const auto& ready) {
        cpu_set_t mask{};
        pinned = !sched_getaffinity(0,sizeof(mask),&mask) &&
                 CPU_COUNT(&mask)==1 && CPU_ISSET(cpu,&mask);
        ready({});
        while (!stop()) std::this_thread::sleep_for(1ms);
    },[]{return 7680000u;},true,16);
    const char* key="IQTAXI_U230_RT_RX_CPU";
    rx.set_rx_enable_chan(1);
    rx.enable_realtime_rx();
    setenv(key,"bad",1);
    rx._start();
    rx._stop();
    bool rejected = false;
    try {rx.start_at(100000);} catch (const std::invalid_argument&) {rejected = true;}
    check(rejected,"missing timed RX CPU validation");
    setenv(key,std::to_string(cpu).c_str(),1);
    rx.start_at(100000);
    rx._stop();
    unsetenv(key);
    check(pinned && !sched_getaffinity(0,sizeof(after),&after) && CPU_EQUAL(&after,&original),
          "RX affinity must apply only to worker");
}
#endif

int main(int argc, char** argv)
try {
    if (argc == 2 && std::string(argv[1]) == "--gap-metrics") {
        check_session_metadata();
        return 0;
    }
#ifdef __linux__
    check_rx_worker_cpu();
#endif
#ifndef _WIN32
    check_full_rate_dual();
    check_realtime_rx_batch();
    check_rx_boundaries(7680000, 1, 4, false);
    check_rx_boundaries(7680000, 1, 4, true);
    check_rx_boundaries(7680000, 2, 8, true);
    check_rx_boundaries(3840000, 1, 4, true);
    check_rx_boundaries(3840000, 1, 2, true, true);
    check_rx_boundaries(5760000, 1, 3, true, true);
    check_rx_boundaries(15360000, 3, 8, true);
    check_rx_boundaries(30720000, 1, 32, true);
    check_rx_boundaries(7680000, 1, 4, true, true);
    check_rx_boundaries(7680000, 3, 8, true, true);
    check_rx_boundaries(30720000, 1, 16, true, true);
#endif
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
    live.set_rx_enable_chan(1);
    live.set_sample_format(MICRORF_FORMAT_INT16);
    live.enable_realtime_rx();
    const auto must_stop = [](auto change) {
        try { change(); } catch (const std::logic_error&) { return; }
        throw std::runtime_error("pending RX was reconfigured or restarted");
    };
    must_stop([&]{ live.set_rx_enable_chan(2); });
    must_stop([&]{ live.set_sample_format(MICRORF_FORMAT_FLOAT32); });
    must_stop([&]{ live._start(); });
    check(live.awaiting_timed_start(), "repeated settings disturbed pending RX");
    live._stop();
    check_single_formats(1);
    check_single_formats(2);
    check_gap_in_dma();
    check_dual_format<float>(MICRORF_FORMAT_FLOAT32);
    check_dual_format<int16_t>(MICRORF_FORMAT_INT16);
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
