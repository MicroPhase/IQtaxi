#include "u230_device_impl.hpp"
#include "u230_r1_rate.hpp"
#include "u230_discovery.hpp"
#include "u230_rx_streamer.hpp"
#include "u230_tx_streamer.hpp"
#include "u230_ad9361_controller.hpp"

#include <stdexcept>
#include <cstdlib>
#include <cmath>
#include <string>

namespace {
#ifdef IQTAXI_HAS_U230_RX_STOP
size_t rx_queue_packets()
{
    const char* value = std::getenv("IQTAXI_U230_RX_QUEUE_PACKETS");
    if (!value) return 4096;
    size_t packets = 0;
    for (; *value; ++value) {
        if (*value < '0' || *value > '9' || packets > 3276)
            throw std::invalid_argument("IQTAXI_U230_RX_QUEUE_PACKETS must be 4096..32768");
        packets = packets * 10 + size_t(*value - '0');
    }
    if (packets < 4096 || packets > 32768)
        throw std::invalid_argument("IQTAXI_U230_RX_QUEUE_PACKETS must be 4096..32768");
    return packets;
}
#endif
[[noreturn]] void unsupported(const char* operation)
{
    throw std::runtime_error(std::string("U230 ") + operation +
                             " is not supported by the current Device backend");
}
}

namespace sdr { namespace driver {

u230_device_impl::u230_device_impl(const std::string& address)
    : u230_device_capabilities(u230::parse_fpga_id(address)),
      _fpga_id(u230::parse_fpga_id(address)),
      _address(std::to_string(_fpga_id))
{
    // U230ControlDevice already owns the canonical ID-based exclusive lease
    // and verifies GET_INFO. Do not pre-probe or acquire a second Device lease.
}

u230_device_impl::~u230_device_impl() = default;
int u230_device_impl::fpga_id() const noexcept { return _fpga_id; }
const std::string& u230_device_impl::address() const noexcept { return _address; }
const api::U230ControlInfo& u230_device_impl::control_info() const { return _control->info(); }
std::string u230_device_impl::get_device_name() { return "U230"; }
const api::DeviceProfile& u230_device_impl::get_profile() const { return api::u230_pcie_profile(); }
api::rx_streamer::sptr u230_device_impl::get_rx_stream()
{
#ifdef IQTAXI_HAS_U230_RX_STOP
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    if (auto stream = _rx_stream.lock()) return stream;
    const auto caps = getStreamCapabilities();
    if (!caps.finite_rx || !(caps.rx_features & 0x4000)) unsupported("RX streamer");
    auto stream = std::make_shared<u230_rx_streamer>(
        [control = _control](const auto& options, const auto& stop, const auto& consume, const auto& armed) {
            control->receiveRxUntilStoppedWithTimebase(options, stop, std::chrono::milliseconds(1000), consume, armed);
        },
        [control = _control] { return control->getRfConfiguration().sample_rate_hz; },
        caps.paired_mask2, rx_queue_packets(), _stream_lifecycle, caps.r1_rx());
    _rx_stream = stream;
    return stream;
#else
    unsupported("RX streamer");
#endif
}
api::tx_streamer::sptr u230_device_impl::get_tx_stream()
{
#ifdef IQTAXI_HAS_U230_CANCEL
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    if (auto stream = _tx_stream.lock()) return stream;
    const auto caps = getStreamCapabilities();
    if (!caps.tx_source_stop) unsupported("TX streamer");
    auto stream = std::make_shared<u230_tx_streamer>(
        [control = _control](const auto& options, const auto& source) {
            return control->transmitTxUntilDrained(options, std::chrono::milliseconds(1000), source);
        },
        [control = _control] { return control->getStreamSampleRate(); }, caps.paired_mask2, 4096, 64, _stream_lifecycle, caps.r1_duplex());
    _tx_stream = stream;
    return stream;
#else
    unsupported("TX streamer");
#endif
}
uint64_t u230_device_impl::getTimeTicks() { return getTimeContext().snapshot.tick; }
void u230_device_impl::setTimestamp(uint64_t tick, uint32_t mode) {
    if(mode==0) setTimeNow(tick);
    else if(mode==1) (void)armTimeNextPps(tick);
    else throw std::invalid_argument("U230 timestamp mode must be 0 (now) or 1 (next PPS)");
}
void u230_device_impl::set_channel_enable(uint32_t) { unsupported("channel configuration"); }
namespace {
void validate_channel(size_t c) {
    if(c>1) throw std::invalid_argument("U230 physical channel must be 0 or 1");
}
}
uint32_t u230_device_impl::getSampleRate() { return getRfConfiguration().sample_rate_hz; }
api::U230Ad9361Report u230_device_impl::initializePhysicalMode(
    api::U230PhysicalMode mode, const api::U230Ad9361Options& options) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    std::lock_guard<std::recursive_mutex> lifecycle(*_stream_lifecycle);
    if (!_rx_stream.expired() || !_tx_stream.expired())
        throw api::U230StateError("stop and release U230 RX/TX handles before changing physical mode");
    return initialize_rf(options, mode);
}
void u230_device_impl::setSampleRate(double rate) {
    if (!std::isfinite(rate) || rate < api::U230StreamCapabilities::normal_rates_hz.minimum ||
        rate > u230::r1_max_hz || std::floor(rate) != rate)
        throw std::invalid_argument("U230 sample rate must be an integer Hz within the device range");
    const auto hz = static_cast<uint32_t>(rate);
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    if (rf_unconfigured()) {
        std::lock_guard<std::recursive_mutex> lifecycle(*_stream_lifecycle);
        api::U230Ad9361Options options;
        options.sample_rate_hz = hz;
        if (hz > u230::native_max_hz && getStreamCapabilities().unified()) {
            initializePhysicalMode(api::U230PhysicalMode::Single, options);
            return;
        }
        initializeRf(options);
        // Match the epoch established by subsequent R1 rate switches.
        const auto caps = getStreamCapabilities();
        if (caps.r1_rx() || caps.unified()) setTimeNow(0);
        return;
    }
    auto config = getRfConfiguration();
    if (config.sample_rate_hz == hz) return;
    config.sample_rate_hz = hz;
    configureRf(config);
}
api::U230RfConfiguration u230_device_impl::configureRf(const api::U230RfConfiguration& config)
{
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    std::lock_guard<std::recursive_mutex> lifecycle(*_stream_lifecycle);
    const auto rx = _rx_stream.lock();
    const auto tx = _tx_stream.lock();
    const bool restart_rx = rx && rx->running();
    const bool restart_tx = tx && tx->running();
    if (!restart_rx && !restart_tx) return u230_device_capabilities::configureRf(config);
    try {
        return _control->tuneRfWithActiveStream(config);
    } catch (const u230_rf_reconfigure_required&) {
        // This signal is raised before the controller writes any RF register.
    }

    if (restart_rx && rx->awaiting_timed_start())
        throw api::U230StateError("U230 RF reconfiguration would cancel a pending timed RX start");

    // A worker still pre-filling TX can have no active DMA yet. STOP joins it
    // before changing the clock and settles every accepted complete packet.
    std::exception_ptr stop_error;
    if (restart_tx) {
        try { tx->set_stream_tx_stop(); }
        catch (...) { stop_error = std::current_exception(); }
    }
    if (restart_rx) {
        try { rx->_stop(); }
        catch (...) { if (!stop_error) stop_error = std::current_exception(); }
    }
    if (stop_error) std::rethrow_exception(stop_error);
    const auto applied = u230_device_capabilities::configureRf(config);
    if (restart_rx) rx->start_after_reconfigure();
    try {
        if (restart_tx) tx->start_after_reconfigure();
    } catch (...) {
        if (restart_rx) {
            try { rx->_stop(); }
            catch (...) {} // The stream retains its DMA fault state.
        }
        throw;
    }
    return applied;
}
void u230_device_impl::set_rx_freq(uint64_t frequency, size_t channel) {
    validate_channel(channel);
    if(frequency<70000000 || frequency>6000000000ULL || (frequency&1))
        throw std::invalid_argument("U230 RX LO requires 70 MHz..6 GHz in 2 Hz steps");
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    auto config=getRfConfiguration();config.rx_lo_hz=frequency;configureRf(config);
}
void u230_device_impl::set_tx_freq(uint64_t frequency, size_t channel) {
    validate_channel(channel);
    if(frequency<47000000 || frequency>6000000000ULL || (frequency&1))
        throw std::invalid_argument("U230 TX LO requires 47 MHz..6 GHz in 2 Hz steps");
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    auto config=getRfConfiguration();config.tx_lo_hz=frequency;configureRf(config);
}
uint64_t u230_device_impl::get_rx_freq(size_t channel) { validate_channel(channel);return getRfConfiguration().rx_lo_hz; }
uint64_t u230_device_impl::get_tx_freq(size_t channel) { validate_channel(channel);return getRfConfiguration().tx_lo_hz; }
uint32_t u230_device_impl::get_rx_gain(size_t channel) {
    validate_channel(channel);const auto gain=getRfConfiguration().rx_gain_db[channel];
    if(gain<0) throw std::range_error("negative U230 RX gain requires signed capability API");
    return static_cast<uint32_t>(gain);
}
uint32_t u230_device_impl::get_tx_atten(size_t channel) {
    validate_channel(channel);const auto atten=getRfConfiguration().tx_attenuation_mdB[channel];
    if(atten%1000) throw std::range_error("fractional U230 TX dB requires milli-dB capability API");
    return atten/1000;
}
void u230_device_impl::set_rx_gain(uint32_t gain, size_t channel) {
    validate_channel(channel);if(gain>77) throw std::invalid_argument("U230 RX gain exceeds 77 dB");
    (void)setRxGain(channel, static_cast<int32_t>(gain));
}
void u230_device_impl::set_tx_atten(uint32_t attenuation, size_t channel) {
    validate_channel(channel);if(attenuation>89) throw std::invalid_argument("U230 legacy attenuation requires integer 0..89 dB");
    (void)setTxAttenuation(channel, attenuation * 1000);
}
void u230_device_impl::set_dma_mode(uint32_t) { unsupported("DMA mode selection"); }

}} // namespace sdr::driver
