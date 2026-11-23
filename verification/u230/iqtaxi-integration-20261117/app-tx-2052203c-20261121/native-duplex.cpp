#include "sdr/api/DeviceCapabilities.hpp"
#include "sdr/api/U230TxStreamer.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <thread>

using namespace sdr::api;
using namespace std::chrono_literals;

int main(int argc, char** argv)
try {
    if ((argc != 4 && argc != 5) || std::string(argv[1]) != "--run")
        throw std::invalid_argument("native-duplex --run MASK tx-first|rx-first|both|starve [PACKETS]");
    const auto mask = std::stoi(argv[2]);
    const std::string order = argv[3];
    if (mask < 1 || mask > 3 || (order != "tx-first" && order != "rx-first" && order != "both" && order != "starve"))
        throw std::invalid_argument("invalid mask or stop order");
    auto device = Device::makeDevice("U230_PCIE", "0");
    auto& controls = *queryU230Capabilities(*device);
    controls.initializeRf();
    auto config = controls.getRfConfiguration();
    config.tx_enabled = false;
    config.tx_attenuation_mdB = {89750, 89750};
    config = controls.configureRf(config);
    if (config.tx_enabled || config.sample_rate_hz != 61440000)
        throw std::runtime_error("unexpected RF configuration");
    auto tx = device->get_tx_stream();
    auto rx = device->get_rx_stream();
    auto& tx_config = *queryU230TxStreamer(*tx);
    tx_config.set_channel_mask(mask);
    rx->set_rx_enable_chan(mask);
    rx->set_sample_format(MICRORF_FORMAT_INT16);
    const auto mtu = tx->get_max_num_samps();
    const auto channels = tx->get_num_channels();
    std::vector<int16_t> a(2 * 32 * mtu, 0x1000), b(a.size(), -0x2000);
    const void* input[]{a.data(), b.data()};
    tx_streamer::buffs_type buffers(input, channels);
    const auto enqueue = [&](size_t packets) {
        uint64_t ignored = 0;
        while (packets) {
            const auto sent = tx->send(buffers, std::min<size_t>(packets, 32) * mtu,
                                       ignored, MICRORF_FORMAT_INT16);
            if (!sent || sent % mtu) throw std::runtime_error("unexpected TX write count");
            packets -= sent / mtu;
        }
    };
    const auto check_played = [&](size_t packets) {
        const auto report = tx_config.playback_report();
        if (report.packets != packets || report.samples_per_channel != mtu * packets ||
            report.last_tick - report.first_tick + 1 != report.samples_per_channel)
            throw std::runtime_error("TX FPGA playback census mismatch");
        std::cout << "PASS_NATIVE_TX packets=" << packets << " ticks=" << report.samples_per_channel
                  << " first=" << report.first_tick << " last=" << report.last_tick << '\n';
    };
    std::atomic<uint64_t> samples{0}, gaps{0};
    std::atomic<bool> reading{false};
    std::future<void> reader;
    const auto start_rx = [&] {
        rx->_start();
        reading = true;
        reader = std::async(std::launch::async, [&] {
            std::vector<int16_t> x(16 * mtu), y(x.size());
            void* output[]{x.data(), y.data()};
            while (reading) {
                int flags = 0;
                uint64_t tick = 0;
                samples += rx->recv_from_fifo_ticks(output, 8 * mtu, flags, tick, 10000);
                if (flags) ++gaps;
            }
        });
    };
    const auto stop_rx = [&] {
        reading = false;
        rx->_stop();
        if (reader.valid()) reader.get();
    };
    const auto rx_progress = [&] {
        const auto before = samples.load();
        const auto end = std::chrono::steady_clock::now() + 300ms;
        while (samples.load() == before && std::chrono::steady_clock::now() < end)
            std::this_thread::sleep_for(1ms);
        if (samples.load() == before) throw std::runtime_error("RX stopped making progress");
    };
    const size_t packets = argc == 5 ? std::stoull(argv[4]) : 4133;
    if (!packets) throw std::invalid_argument("packet count must be positive");
    try {
        start_rx();
        tx->set_stream_tx_start();
        enqueue(packets);
        rx_progress();
        if (order == "rx-first") {
            stop_rx();
            start_rx();
            rx_progress();
            tx->set_stream_tx_stop();
            stop_rx();
        } else if (order == "tx-first") {
            tx->set_stream_tx_stop();
            check_played(packets);
            rx_progress();
            tx->set_stream_tx_start();
            enqueue(5);
            tx->set_stream_tx_stop();
            rx_progress();
            stop_rx();
        } else if (order == "starve") {
            std::this_thread::sleep_for(650ms);
            bool starved = false;
            try { tx->set_stream_tx_stop(); }
            catch (const std::runtime_error& e) {
                if (std::string(e.what()).find("stopped supplying IQ packets") == std::string::npos) throw;
                starved = true;
                std::cout << "PASS_NATIVE_STARVATION reason=" << e.what() << '\n';
            }
            if (!starved) throw std::runtime_error("application starvation returned successful STOP");
            rx_progress();
            tx->set_stream_tx_start();
            enqueue(5);
            tx->set_stream_tx_stop();
            rx_progress();
            stop_rx();
        } else {
            auto stop_tx = std::async(std::launch::async, [&] { tx->set_stream_tx_stop(); });
            stop_rx();
            stop_tx.get();
        }
    } catch (...) {
        reading = false;
        try { rx->_stop(); } catch (...) {}
        try { tx->set_stream_tx_stop(); } catch (...) {}
        throw;
    }
    check_played(order == "tx-first" || order == "starve" ? 5 : packets);
    std::cout << "PASS_NATIVE_DUPLEX mask=" << mask << " order=" << order
              << " rx_samples=" << samples << " rx_gap_events=" << gaps << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL_NATIVE_DUPLEX " << error.what() << '\n';
    return 1;
}
