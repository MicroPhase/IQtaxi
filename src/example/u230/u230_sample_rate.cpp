// u230_sample_rate [Hz ...] -- no arguments only queries the loaded image.
// Receive SC16 on RX1. The RF transmitter stays muted.
#include <sdr/api/DeviceCapabilities.hpp>
#include <sdr/api/U230RxStreamer.hpp>
#include <array>
#include <charconv>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace sdr::api;
using Clock = std::chrono::steady_clock;

int main(int argc, char** argv) try
{
    auto dev = Device::makeDevice("U230_PCIE", "0");
    auto* caps = dev ? queryU230Capabilities(*dev) : nullptr;
    if (!caps) throw std::runtime_error("U230 backend unavailable");
    const auto streams = caps->getStreamCapabilities();
    // This example uses only RX1, so select the full-range physical format
    // before creating a streamer, even if the first requested rate is low.
    const auto range = streams.unified() ? U230StreamCapabilities::r1_rates_hz
                                         : streams.sampleRateRange();
    std::cout << "Hz: " << uint32_t(range.minimum) << ".." << uint32_t(range.maximum)
              << " step=" << uint32_t(range.step) << std::endl;
    if (argc == 1) return 0;

    std::vector<uint32_t> rates;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        uint32_t hz = 0;
        const auto end = arg.data() + arg.size();
        const auto result = std::from_chars(arg.data(), end, hz);
        if (result.ec != std::errc{} || result.ptr != end || hz < range.minimum ||
            hz > range.maximum || (hz - uint32_t(range.minimum)) % uint32_t(range.step))
            throw std::invalid_argument("expected integer Hz on the reported grid");
        rates.push_back(hz);
    }

    if (streams.unified() && !streams.r1_duplex() &&
        rates.front() <= U230StreamCapabilities::normal_rates_hz.maximum) {
        auto* fmt = queryU230PhysicalModeControl(*dev);
        if (!fmt) throw std::runtime_error("physical mode API unavailable");
        U230Ad9361Options options;
        options.sample_rate_hz = rates.front();
        fmt->initializePhysicalMode(U230PhysicalMode::Single, options);
    } else {
        dev->setSampleRate(rates.front());
    }
    auto rx = dev->get_rx_stream();
    auto* reader = queryU230RxStreamer(*rx);
    if (!reader) throw std::runtime_error("U230 RX metadata unavailable");
    std::array<int16_t, 2 * 4096> iq{};
    void* buffers[] = {iq.data()};
    uint64_t next = 0, generation = 0;
    rx->set_stream_rx_start();
    try {
        for (size_t i = 0; i < rates.size(); ++i) {
            const bool changed = i && rates[i] != rates[i - 1];
            const auto start = Clock::now();
            if (i) dev->setSampleRate(rates[i]);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
            const auto hz = dev->getSampleRate();
            // The normal 2R profile can read back 2083333 at its lower limit.
            if (hz != rates[i] && !(rates[i] == 2083334 && hz == 2083333))
                throw std::runtime_error("sample rate readback mismatch");

            bool boundary = false;
            uint64_t count = 0;
            while (count < hz / 4) {
                U230RxMetadata md;
                int flags = 0;
                const auto n = reader->recv_with_metadata(buffers, iq.size()/2, flags, md, 1000000);
                if (!n && changed && !count && !boundary && flags == RX_FIFO_FLAG_DISCONTINUITY_BEFORE) {
                    boundary = true; // New clock: do not join the two time axes.
                    continue;
                }
                if (!n || flags || boundary != changed || md.sample_rate_hz != hz)
                    throw std::runtime_error("RX timeout, gap or stale rate");
                if (!count && (!i || changed)) {
                    if (i && generation == md.session_generation)
                        throw std::runtime_error("missing RX restart");
                    generation = md.session_generation;
                    next = md.first_tick;
                }
                if (generation != md.session_generation || md.first_tick != next)
                    throw std::runtime_error("unexpected RX restart or timestamp jump");
                next += n;
                count += n;
            }
            std::cout << "hz=" << hz << " samples=" << count << " generation=" << generation
                      << " boundary=" << boundary << " switch_ms=" << ms.count() << std::endl;
        }
    } catch (...) {
        try { rx->_stop(); }
        catch (const std::exception& e) { std::cerr << "RX stop: " << e.what() << '\n'; }
        throw;
    }
    rx->_stop();
    return 0;
} catch (const std::exception& e) {
    std::cerr << "U230: " << e.what() << '\n';
    return 1;
}
