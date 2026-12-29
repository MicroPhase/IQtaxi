// Hardware-only. Single Device, same stream handles, idle changes between
// timed bursts. Internal digital loopback; never select the RF output route.
#include <sdr/api/DeviceCapabilities.hpp>
#include <sdr/api/U230ControlDevice.hpp>
#include <string_view>
#include <sdr/api/U230RxStreamer.hpp>
#include <sdr/api/U230TxStreamer.hpp>
#include <algorithm>
#include <complex>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>

using namespace sdr::api;
using namespace std::chrono_literals;
using IQ = std::complex<int16_t>;

static void check(bool ok, const char* what)
{
    if (!ok) throw std::runtime_error(what);
}

// Single: compare every sample in digital loopback. Dual: the RF DAC
// stays on zero; verify the two-channel DMA stream and FPGA playback.
static void exercise(Device& dev, U230DeviceCapabilities& caps, bool single,
                     std::initializer_list<uint32_t> rates, uint8_t dual_mask = 3)
{
    auto& route = dynamic_cast<U230R1TxControl&>(dev);
    auto& recovery = dynamic_cast<U230StreamRecovery&>(dev);
    const uint8_t mask = single ? 1 : dual_mask;
    const unsigned channels = mask == 3 ? 2 : 1;
    auto rx = dev.get_rx_stream();
    auto tx = dev.get_tx_stream();
    auto& input = dynamic_cast<U230RxStreamer&>(*rx);
    auto& arm = dynamic_cast<U230RxTimedStart&>(*rx);
    auto& output = dynamic_cast<U230TxStreamer&>(*tx);
    rx->set_rx_enable_chan(mask);
    output.set_channel_mask(mask);
    const size_t guard = 16*1020/channels, n = 256*1020/channels-3;
    std::vector<IQ> data(n), expected(n), received(n+2*guard);
    std::vector<IQ> second(n), other_rx(received.size());
    std::mt19937 prng(230);
    if (single) route.enableR1Tx(U230R1Route::DigitalLoopback);
    try {
        for (auto hz : rates) {
            dev.setSampleRate(hz);
            const auto config = caps.getRfConfiguration();
            check(config.sample_rate_hz == hz && config.tx_enabled==single &&
                  (single || config.tx_attenuation_mdB[1]==89750) &&
                  config.tx_attenuation_mdB[0] == 89750, "clock or loopback route changed");
            for (size_t k = 0; k < n; ++k) {
                const int i = int(prng() & 4095) - 2048;
                const int q = int(prng() & 4095) - 2048;
                data[k] = IQ(i*16,q*16);
                expected[k] = IQ(i,q);
                second[k] = IQ(q*16, i*16);
            }
            const auto clock = caps.getTimeContext();
            check(clock.rate_valid && clock.sample_rate_hz == hz, "timebase");
            const uint64_t first = (clock.snapshot.tick + hz/8 + 1) & ~uint64_t{1};
            const auto target = first + guard;
            arm.start_at(first);
            output.set_start_tick(target);
            tx->set_stream_tx_start();
            // A complete burst fits in the host ring before the timed launch.
            for (size_t pos = 0; pos < n;) {
                const void* in[] = {data.data()+pos, second.data()+pos};
                tx_packet_metadata md{};
                md.flags_valid = md.end_of_burst = true;
                md.start_of_burst = md.has_time = !pos;
                md.timestamp = target;
                const auto m = output.send_for_with_metadata({in,channels},n-pos,MICRORF_FORMAT_INT16,md,500ms);
                check(m && m<=n-pos, "short TX");
                pos += m;
            }
            for (size_t pos = 0; pos < received.size();) {
                void* out[] = {received.data()+pos, other_rx.data()+pos};
                int flags = 0;
                U230RxMetadata md;
                const auto m = input.recv_with_metadata(out,received.size()-pos,flags,md,1000000);
                check(m && !flags && md.first_tick == first+pos && md.sample_rate_hz == hz &&
                      md.timebase.rate_valid && md.timebase.epoch == clock.snapshot.epoch, "RX metadata");
                pos += m;
            }
            tx->set_stream_tx_stop();
            rx->_stop();
            const auto played = output.playback_report();
            check(played.first_tick == target && played.last_tick == target+n+2 &&
                  played.samples_per_channel == n+3, "TX playback");
            if (!single) {
                if (channels == 2) check(received != other_rx, "identical RX channels");
                else check(std::any_of(received.begin(),received.end(),[](IQ x){return x!=IQ{};}), "empty RX lane");
                std::cout << "DUAL_MUTED hz=" << hz << " mask=" << unsigned(mask) << " played_per_channel="
                          << played.samples_per_channel << " padding=3" << std::endl;
                continue;
            }
            const auto it = std::search(received.begin(),received.end(),expected.begin(),expected.begin()+32);
            check(it != received.end() && size_t(received.end()-it) >= n+3, "missing signature");
            check(std::equal(expected.begin(),expected.end(),it), "payload mismatch");
            check(std::all_of(it+n,received.end(),[](IQ x){return x==IQ{};}), "nonzero padding");
            std::cout << "LOOPBACK hz=" << hz << " verified=" << n << " padding=3 delay="
                      << (it-received.begin())-int64_t(guard) << " epoch=" << clock.snapshot.epoch
                      << std::endl;
        }
    } catch (...) {
        try { tx->set_stream_tx_stop(); } catch (const std::exception& e) { std::cerr << e.what() << '\n'; }
        try { rx->_stop(); } catch (const std::exception& e) { std::cerr << e.what() << '\n'; }
        recovery.muteRfTx();
        throw;
    }
    recovery.muteRfTx();
    check(!caps.getRfConfiguration().tx_enabled, "mute readback");

}

int main(int argc, char** argv) try
{
    const bool unified = argc==2 && std::string_view(argv[1])=="--unified";
    check(argc==1 || unified, "usage: u230_r1_native_rates [--unified]");
    auto dev = Device::makeDevice("U230_PCIE", "0");
    auto* caps = dev ? queryU230Capabilities(*dev) : nullptr;
    check(caps, "U230 unavailable");
    if (unified) {
        auto* format = queryU230PhysicalModeControl(*dev);
        check(format && caps->getStreamCapabilities().unified(), "requires unified image");
        U230Ad9361Options options;
        options.sample_rate_hz = 122880000;
        bool rejected = false;
        try { format->initializePhysicalMode(U230PhysicalMode::Dual, options); }
        catch (const std::invalid_argument&) { rejected = true; }
        check(rejected, "dual high rate accepted");
        auto select = [&](U230PhysicalMode mode, uint32_t hz) {
            options.sample_rate_hz = hz;
            const auto report = format->initializePhysicalMode(mode, options);
            const auto current = caps->getStreamCapabilities();
            const bool single = mode == U230PhysicalMode::Single;
            check(current.unified() && current.r1_duplex()==single && current.paired_mask2!=single &&
                  report.sample_rate_hz==hz && report.tx_sample_rate_hz==hz &&
                  !caps->getRfConfiguration().tx_enabled && caps->getTimeContext().rate_valid,
                  "mode negotiation, rate, mute or timebase");
            std::cout << "MODE single=" << single << " hz=" << hz << std::endl;
        };
        select(U230PhysicalMode::Dual, 7680000);
        {
            auto held = dev->get_rx_stream();
            rejected = false;
            try { format->initializePhysicalMode(U230PhysicalMode::Single, options); }
            catch (const U230StateError&) { rejected = true; }
            check(rejected, "mode changed under an existing streamer");
        }
        exercise(*dev, *caps, false, {7680000});
        select(U230PhysicalMode::Single, 61440000);
        exercise(*dev, *caps, true, {61440000,61441000,122880000,30720000});
        select(U230PhysicalMode::Dual, 61440000);
        for (uint8_t mask : {1, 2, 3}) exercise(*dev, *caps, false, {61440000}, mask);
        std::cout << "PASS_U230_UNIFIED_NATIVE_RATES\n";
        return 0;
    }
    check(caps->getStreamCapabilities().r1_duplex(), "requires R1 duplex");
    dev->setSampleRate(30720000);
    exercise(*dev, *caps, true, {30720000,122880000,3840000,61440000,61441000,
                                 2084000,3125000,40000000,40001000,92160000,30720000});
    std::cout << "PASS_U230_R1_NATIVE_RATES\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << "U230_R1_FAILED " << e.what() << '\n';
    return 1;
}
