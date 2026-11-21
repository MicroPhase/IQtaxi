#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.h>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Logger.hpp>
#include <SoapySDR/Registry.hpp>

#include "sdr/api/Device.hpp"
#include "sdr/api/DeviceCapabilities.hpp"
#include "src/driver/U230/u230_discovery.hpp"

#include <cmath>
#include <mutex>

namespace {
namespace api = sdr::api;
namespace u230 = sdr::driver::u230;
constexpr char driver_name[] = "U230_PCIE";

std::string address(const SoapySDR::Kwargs& args)
{
    const auto it = args.find("addr");
    return it == args.end() ? "0" : it->second;
}

bool matches(const SoapySDR::Kwargs& args, const char* key, const char* first, const char* second)
{
    const auto it = args.find(key);
    return it == args.end() || it->second == first || it->second == second;
}

bool matches_u230(const SoapySDR::Kwargs& args)
{
    return matches(args, "driver", driver_name, driver_name) &&
           matches(args, "device", "U230", driver_name) &&
           matches(args, "product", "U230", driver_name) &&
           matches(args, "transport", "pcie", "pcie");
}

SoapySDR::KwargsList find_u230(const SoapySDR::Kwargs& args)
{
    if (!matches_u230(args)) return {};
    const auto result = u230::probe(address(args));
    if (result.status != u230::probe_status::available) return {};
    return {{{"driver", driver_name}, {"device", "U230"}, {"addr", result.info.addr},
             {"label", "U230 PCIe (FPGA " + result.info.addr + ")"}}};
}

class U230Soapy final : public SoapySDR::Device {
public:
    explicit U230Soapy(const SoapySDR::Kwargs& args)
        : _address(u230::normalize_address(address(args))),
          _device(api::Device::makeDevice(driver_name, _address)),
          _caps(*api::queryU230Capabilities(*_device)),
          _rx_channels(_caps.getStreamCapabilities().paired_mask2 ? 2 : 1)
    {
        api::U230Ad9361Options options;
        options.sample_rate_hz = 4000000;
        options.bandwidth_hz = 3000000;
        _caps.initializeRf(options);
        auto config = _caps.getRfConfiguration();
        config.tx_enabled = false;
        config.tx_attenuation_mdB = {89750, 89750};
        _caps.configureRf(config);
    }

    ~U230Soapy() override
    {
        if (_rx) (void)stop(_rx);
    }

    std::string getDriverKey() const override { return driver_name; }
    std::string getHardwareKey() const override { return "U230"; }
    SoapySDR::Kwargs getHardwareInfo() const override
    {
        return {{"addr", _address}, {"transport", "pcie"}, {"frontend", "AD9361"}};
    }
    size_t getNumChannels(int direction) const override { return direction == SOAPY_SDR_RX ? _rx_channels : 0; }
    bool getFullDuplex(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        return false;
    }
    std::vector<std::string> getStreamFormats(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        return {SOAPY_SDR_CS16, SOAPY_SDR_CF32};
    }
    std::string getNativeStreamFormat(int direction, size_t channel, double& full_scale) const override
    {
        check_rx(direction, channel);
        full_scale = 2048.0;
        return SOAPY_SDR_CS16;
    }

    SoapySDR::Stream* setupStream(int direction, const std::string& format,
            const std::vector<size_t>& channels, const SoapySDR::Kwargs& args) override
    {
        std::lock_guard<std::mutex> lock(_stream_mutex);
        if (_rx) throw std::runtime_error("U230 supports one RX stream per device");
        if (!args.empty()) throw std::invalid_argument("U230 RX stream arguments are unsupported");
        const auto physical = channels.empty() ? std::vector<size_t>{0} : channels;
        uint8_t mask = 0;
        for (auto channel : physical) {
            check_rx(direction, channel);
            const auto bit = uint8_t(1u << channel);
            if (mask >= bit) throw std::invalid_argument("U230 RX channels must be unique and in physical order");
            mask |= bit;
        }
        uint32_t native;
        if (format == SOAPY_SDR_CS16) native = MICRORF_FORMAT_INT16;
        else if (format == SOAPY_SDR_CF32) native = MICRORF_FORMAT_FLOAT32;
        else throw std::invalid_argument("U230 RX supports CS16 and CF32");
        auto streamer = _device->get_rx_stream();
        streamer->set_rx_enable_chan(mask);
        streamer->set_sample_format(native);
        _rx = std::move(streamer);
        return handle();
    }

    void closeStream(SoapySDR::Stream* stream) override
    {
        std::lock_guard<std::mutex> lock(_stream_mutex);
        if (!_rx || stream != handle()) throw std::invalid_argument("invalid U230 RX stream");
        _active = false;
        const auto result = stop(_rx);
        _rx.reset();
        if (result) throw std::runtime_error("U230 RX failed to stop cleanly");
    }

    size_t getStreamMTU(SoapySDR::Stream* stream) const override
    {
        const auto rx = get_stream(stream);
        if (!rx) throw std::invalid_argument("invalid U230 RX stream");
        return rx->get_request_num_samps();
    }

    int activateStream(SoapySDR::Stream* stream, int flags, long long time_ns, size_t elems) override
    {
        if (flags || time_ns || elems) return SOAPY_SDR_NOT_SUPPORTED;
        std::lock_guard<std::mutex> lock(_stream_mutex);
        if (!_rx || stream != handle()) return SOAPY_SDR_STREAM_ERROR;
        try { _rx->_start(); }
        catch (const std::exception& e) { return stream_error(e); }
        _active = true;
        return 0;
    }

    int deactivateStream(SoapySDR::Stream* stream, int flags, long long time_ns) override
    {
        if (flags || time_ns) return SOAPY_SDR_NOT_SUPPORTED;
        std::lock_guard<std::mutex> lock(_stream_mutex);
        if (!_rx || stream != handle()) return SOAPY_SDR_STREAM_ERROR;
        _active = false;
        return stop(_rx);
    }

    int readStream(SoapySDR::Stream* stream, void* const* buffs, size_t count, int& flags,
                   long long& time_ns, long timeout_us) override
    {
        flags = 0;
        const auto rx = get_stream(stream);
        if (!rx) return SOAPY_SDR_STREAM_ERROR;
        if (!count) return 0;
        try {
            const auto received = rx->recv_from_fifo(buffs, count, flags, time_ns, timeout_us);
            if (flags & api::RX_FIFO_FLAG_DISCONTINUITY_BEFORE) {
                flags = 0;
                return SOAPY_SDR_OVERFLOW;
            }
            if (!received) return SOAPY_SDR_TIMEOUT;
            flags = SOAPY_SDR_HAS_TIME;
            return static_cast<int>(received);
        } catch (const std::exception& e) { return stream_error(e); }
    }

    std::vector<std::string> listFrequencies(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        return {"RF"};
    }
    SoapySDR::RangeList getFrequencyRange(int direction, size_t channel) const override
    {
        return getFrequencyRange(direction, channel, "RF");
    }
    SoapySDR::RangeList getFrequencyRange(int direction, size_t channel, const std::string& name) const override
    {
        check_rx(direction, channel);
        check_name(name, "RF");
        const auto& f = _device->get_profile().rx_frequency_hz;
        return {{f.minimum, f.maximum, f.step}};
    }
    void setFrequency(int direction, size_t channel, double frequency, const SoapySDR::Kwargs& args) override
    {
        setFrequency(direction, channel, "RF", frequency, args);
    }
    void setFrequency(int direction, size_t channel, const std::string& name, double frequency,
                      const SoapySDR::Kwargs&) override
    {
        const auto range = getFrequencyRange(direction, channel, name).front();
        if (!std::isfinite(frequency) || frequency < range.minimum() || frequency > range.maximum())
            throw std::invalid_argument("U230 RX frequency out of range");
        const auto lo = static_cast<uint64_t>(std::round(frequency / 2) * 2);
        std::lock_guard<std::mutex> rf_lock(_rf_mutex);
        if (lo == _device->get_rx_freq(channel)) return;
        std::lock_guard<std::mutex> stream_lock(_stream_mutex);
        const bool restart = _active;
        if (restart) {
            _active = false;
            _rx->_stop();
        }
        _device->set_rx_freq(lo, channel);
        if (restart) {
            _rx->_start();
            _active = true;
        }
    }
    double getFrequency(int direction, size_t channel) const override { return getFrequency(direction, channel, "RF"); }
    double getFrequency(int direction, size_t channel, const std::string& name) const override
    {
        check_rx(direction, channel);
        check_name(name, "RF");
        return static_cast<double>(_device->get_rx_freq(channel));
    }
    SoapySDR::RangeList getSampleRateRange(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        return {{2083334, 61440000, 1}};
    }
    double getSampleRate(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        return _device->getSampleRate();
    }
    void setSampleRate(int direction, size_t channel, double rate) override
    {
        check_rx(direction, channel);
        std::lock_guard<std::mutex> lock(_rf_mutex);
        _device->setSampleRate(rate);
    }
    std::vector<std::string> listGains(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        return {"RF"};
    }
    SoapySDR::Range getGainRange(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        // AD9361 gain tables depend on LO band.
        const auto lo = _device->get_rx_freq(channel);
        if (lo <= 1300000000ULL) return {-1, 73, 1};
        if (lo <= 4000000000ULL) return {-3, 71, 1};
        return {-3, 62, 1};
    }
    SoapySDR::Range getGainRange(int direction, size_t channel, const std::string& name) const override
    {
        check_name(name, "RF");
        return getGainRange(direction, channel);
    }
    void setGain(int direction, size_t channel, double gain) override { setGain(direction, channel, "RF", gain); }
    void setGain(int direction, size_t channel, const std::string& name, double gain) override
    {
        std::lock_guard<std::mutex> lock(_rf_mutex);
        const auto range = getGainRange(direction, channel, name);
        if (!std::isfinite(gain) || gain < range.minimum() || gain > range.maximum())
            throw std::invalid_argument("U230 RX gain out of range");
        auto config = _caps.getRfConfiguration();
        config.rx_gain_db[channel] = static_cast<int32_t>(std::round(gain));
        _caps.configureRf(config);
    }
    double getGain(int direction, size_t channel) const override { return getGain(direction, channel, "RF"); }
    double getGain(int direction, size_t channel, const std::string& name) const override
    {
        check_rx(direction, channel);
        check_name(name, "RF");
        return _caps.getRfConfiguration().rx_gain_db[channel];
    }
    double getBandwidth(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        return _caps.getRfConfiguration().rx_bandwidth_hz;
    }
    void setBandwidth(int direction, size_t channel, double bandwidth) override
    {
        check_rx(direction, channel);
        if (!std::isfinite(bandwidth) || bandwidth < 200000 || bandwidth > 56000000)
            throw std::invalid_argument("U230 RX bandwidth out of range");
        std::lock_guard<std::mutex> lock(_rf_mutex);
        auto config = _caps.getRfConfiguration();
        config.rx_bandwidth_hz = static_cast<uint32_t>(std::round(bandwidth));
        _caps.configureRf(config);
    }
    SoapySDR::RangeList getBandwidthRange(int direction, size_t channel) const override
    {
        check_rx(direction, channel);
        return {{200000, 56000000}};
    }

private:
    static int stream_error(const std::exception& error)
    {
        SoapySDR::logf(SOAPY_SDR_ERROR, "U230 RX: %s", error.what());
        return SOAPY_SDR_STREAM_ERROR;
    }
    static int stop(const api::rx_streamer::sptr& rx)
    {
        try { rx->_stop(); }
        catch (const std::exception& e) { return stream_error(e); }
        return 0;
    }
    void check_rx(int direction, size_t channel) const
    {
        if (direction != SOAPY_SDR_RX || channel >= _rx_channels)
            throw std::invalid_argument("unsupported U230 direction or physical RX channel");
    }
    static void check_name(const std::string& name, const char* expected)
    {
        if (name != expected) throw std::invalid_argument("unknown U230 RF component");
    }
    SoapySDR::Stream* handle() const { return reinterpret_cast<SoapySDR::Stream*>(const_cast<U230Soapy*>(this)); }
    api::rx_streamer::sptr get_stream(SoapySDR::Stream* stream) const
    {
        std::lock_guard<std::mutex> lock(_stream_mutex);
        return stream == handle() ? _rx : nullptr;
    }

    const std::string _address;
    const std::shared_ptr<api::Device> _device;
    api::U230DeviceCapabilities& _caps;
    const size_t _rx_channels;
    mutable std::mutex _stream_mutex;
    std::mutex _rf_mutex;
    api::rx_streamer::sptr _rx;
    bool _active = false;
};

SoapySDR::Device* make_u230(const SoapySDR::Kwargs& args)
{
    if (!matches_u230(args)) throw std::invalid_argument("U230 PCIe discovery arguments do not match");
    return new U230Soapy(args);
}

static const SoapySDR::Registry registry(driver_name, &find_u230, &make_u230, SOAPY_SDR_ABI_VERSION);
}
