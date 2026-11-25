#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.h>
#include <SoapySDR/Formats.hpp>
#include <SoapySDR/Logger.hpp>
#include <SoapySDR/Registry.hpp>

#include "sdr/api/Device.hpp"
#include "sdr/api/DeviceCapabilities.hpp"
#include "sdr/api/U230ControlDevice.hpp"
#include "sdr/api/U230TxStreamer.hpp"
#include "src/driver/U230/u230_discovery.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <limits>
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

std::string tx_mode(const SoapySDR::Kwargs& args)
{
    const auto it = args.find("tx_mode");
    const auto mode = it == args.end() ? "off" : it->second;
    if (mode != "off" && mode != "muted" && mode != "rf")
        throw std::invalid_argument("U230 tx_mode must be off, muted or rf");
    return mode;
}

class U230Soapy final : public SoapySDR::Device {
public:
    struct TxStream {
        api::tx_streamer::sptr streamer;
        uint8_t mask = 0;
        uint32_t format = 0;
        size_t mtu = 0;
        size_t channels = 0;
        size_t element_bytes = 0;
        std::atomic<bool> active{false};
        std::atomic<uint64_t> generation{0};
        std::mutex write_mutex;
        size_t partial = 0;
        std::array<std::array<uint8_t, 1020 * 8>, 2> tail;
    };

    explicit U230Soapy(const SoapySDR::Kwargs& args)
        : _address(u230::normalize_address(address(args))),
          _device(api::Device::makeDevice(driver_name, _address)),
          _caps(*api::queryU230Capabilities(*_device)),
          _rx_channels(_caps.getStreamCapabilities().paired_mask2 ? 2 : 1),
          _tx_mode(tx_mode(args))
    {
#ifdef IQTAXI_SOAPY_U230_TX
        if (_tx_mode != "off") {
            // Probe the same capability gate used by the native TX adapter.
            (void)_device->get_tx_stream();
            _tx_channels = _rx_channels;
        }
#endif
        if (_tx_mode != "off" && !_tx_channels)
            throw std::invalid_argument("U230 Soapy TX requires ordered FPGA playback and DMA settlement support");
        api::U230Ad9361Options options;
        options.sample_rate_hz = 4000000;
        options.bandwidth_hz = 3000000;
        _caps.initializeRf(options);
        auto config = _caps.getRfConfiguration();
        config.tx_enabled = _tx_mode == "rf";
        config.tx_attenuation_mdB = {89750, 89750};
        _caps.configureRf(config);
    }

    ~U230Soapy() override
    {
        if (_tx) (void)stop_tx(*_tx);
        if (_rx) (void)stop(_rx);
        if (_tx_mode == "rf") {
            try {
                auto config = _caps.getRfConfiguration();
                config.tx_enabled = false;
                _caps.configureRf(config);
            } catch (const std::exception& e) { (void)stream_error(e); }
        }
    }

    std::string getDriverKey() const override { return driver_name; }
    std::string getHardwareKey() const override { return "U230"; }
    SoapySDR::Kwargs getHardwareInfo() const override
    {
        return {{"addr", _address}, {"transport", "pcie"}, {"frontend", "AD9361"}};
    }
    size_t getNumChannels(int direction) const override
    {
        if (direction == SOAPY_SDR_RX) return _rx_channels;
        if (direction == SOAPY_SDR_TX) return _tx_channels;
        return 0;
    }
    bool getFullDuplex(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        return _tx_channels != 0;
    }
    std::vector<std::string> getStreamFormats(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        return {SOAPY_SDR_CS16, SOAPY_SDR_CF32};
    }
    std::string getNativeStreamFormat(int direction, size_t channel, double& full_scale) const override
    {
        check_channel(direction, channel);
        full_scale = direction == SOAPY_SDR_RX ? 2048.0 : 32768.0;
        return SOAPY_SDR_CS16;
    }

    SoapySDR::Stream* setupStream(int direction, const std::string& format,
            const std::vector<size_t>& channels, const SoapySDR::Kwargs& args) override
    {
        std::lock_guard<std::mutex> lifecycle(_lifecycle_mutex);
        std::lock_guard<std::mutex> lock(_stream_mutex);
        if (!args.empty()) throw std::invalid_argument("U230 stream arguments are unsupported");
        const auto physical = channels.empty() ? std::vector<size_t>{0} : channels;
        uint8_t mask = 0;
        for (auto channel : physical) {
            check_channel(direction, channel);
            const auto bit = uint8_t(1u << channel);
            if (mask >= bit) throw std::invalid_argument("U230 channels must be unique and in physical order");
            mask |= bit;
        }
        uint32_t native;
        if (format == SOAPY_SDR_CS16) native = MICRORF_FORMAT_INT16;
        else if (format == SOAPY_SDR_CF32) native = MICRORF_FORMAT_FLOAT32;
        else throw std::invalid_argument("U230 supports CS16 and CF32");
        if (direction == SOAPY_SDR_TX) {
            if (_tx) throw std::runtime_error("U230 supports one TX stream per device");
            auto tx = std::make_shared<TxStream>();
            tx->streamer = _device->get_tx_stream();
            api::queryU230TxStreamer(*tx->streamer)->set_channel_mask(mask);
            tx->mask = mask;
            tx->channels = physical.size();
            tx->mtu = tx->streamer->get_max_num_samps();
            tx->format = native;
            tx->element_bytes = native == MICRORF_FORMAT_INT16 ? 4 : 8;
            _tx = std::move(tx);
            return tx_handle();
        }
        if (_rx) throw std::runtime_error("U230 supports one RX stream per device");
        auto streamer = _device->get_rx_stream();
        streamer->set_rx_enable_chan(mask);
        streamer->set_sample_format(native);
        _rx = std::move(streamer);
        _rx_mask = mask;
        return handle();
    }

    void closeStream(SoapySDR::Stream* stream) override
    {
        std::lock_guard<std::mutex> lifecycle(_lifecycle_mutex);
        if (_tx && stream == tx_handle()) {
            const auto result = stop_tx(*_tx);
            std::lock_guard<std::mutex> lock(_stream_mutex);
            _tx.reset();
            if (result) throw std::runtime_error("U230 TX failed to stop cleanly");
            return;
        }
        if (!_rx || stream != handle()) throw std::invalid_argument("invalid U230 RX stream");
        _active = false;
        const auto result = stop(_rx);
        std::lock_guard<std::mutex> lock(_stream_mutex);
        _rx.reset();
        if (result) throw std::runtime_error("U230 RX failed to stop cleanly");
    }

    size_t getStreamMTU(SoapySDR::Stream* stream) const override
    {
        std::lock_guard<std::mutex> lock(_stream_mutex);
        if (_tx && stream == tx_handle()) return _tx->mtu;
        if (_rx && stream == handle()) return _rx->get_request_num_samps();
        throw std::invalid_argument("invalid U230 stream");
    }

    int activateStream(SoapySDR::Stream* stream, int flags, long long time_ns, size_t elems) override
    {
        if (flags || time_ns || elems) return SOAPY_SDR_NOT_SUPPORTED;
        std::lock_guard<std::mutex> lifecycle(_lifecycle_mutex);
        if (_tx && stream == tx_handle()) {
            if (_tx->active || (_active && _tx->mask != _rx_mask)) return SOAPY_SDR_STREAM_ERROR;
            try { _tx->streamer->set_stream_tx_start(); }
            catch (const std::exception& e) { return stream_error(e); }
            ++_tx->generation;
            _tx->active = true;
            return 0;
        }
        if (!_rx || stream != handle() || (_tx && _tx->active && _tx->mask != _rx_mask))
            return SOAPY_SDR_STREAM_ERROR;
        try { _rx->_start(); }
        catch (const std::exception& e) { return stream_error(e); }
        _active = true;
        return 0;
    }

    int deactivateStream(SoapySDR::Stream* stream, int flags, long long time_ns) override
    {
        if (flags || time_ns) return SOAPY_SDR_NOT_SUPPORTED;
        std::lock_guard<std::mutex> lifecycle(_lifecycle_mutex);
        if (_tx && stream == tx_handle()) return stop_tx(*_tx);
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

    int writeStream(SoapySDR::Stream* stream, const void* const* buffs, size_t count,
                    int& flags, long long time_ns, long timeout_us) override
    {
        // MORE_FRAGMENTS is advisory. Time and burst flags require hardware
        // semantics beyond the continuous sample stream.
        if ((flags & ~SOAPY_SDR_MORE_FRAGMENTS) || time_ns) return SOAPY_SDR_NOT_SUPPORTED;
        if (timeout_us < 0 || (count && !buffs)) return SOAPY_SDR_STREAM_ERROR;
        flags = 0;
        std::shared_ptr<TxStream> tx;
        uint64_t generation;
        {
            std::lock_guard<std::mutex> lock(_stream_mutex);
            if (!_tx || stream != tx_handle() || !_tx->active) return SOAPY_SDR_STREAM_ERROR;
            tx = _tx;
            generation = tx->generation;
        }
        std::lock_guard<std::mutex> write(tx->write_mutex);
        if (!tx->active || generation != tx->generation) return SOAPY_SDR_STREAM_ERROR;
        if (!count) return 0;
        for (size_t channel = 0; channel < tx->channels; ++channel)
            if (!buffs[channel]) return SOAPY_SDR_STREAM_ERROR;
        try {
            const auto timeout = std::chrono::microseconds(timeout_us);
            auto& native = *api::queryU230TxStreamer(*tx->streamer);
            if (!tx->partial && count >= tx->mtu) {
                const auto whole = std::min<size_t>(count, std::numeric_limits<int>::max()) / tx->mtu * tx->mtu;
                const auto sent = native.send_for({buffs, tx->channels}, whole, tx->format, timeout);
                return sent ? static_cast<int>(sent) : SOAPY_SDR_TIMEOUT;
            }
            const auto next = std::min(count, tx->mtu - tx->partial);
            const void* packet[2]{};
            for (size_t channel = 0; channel < tx->channels; ++channel) {
                auto* tail = tx->tail[channel].data();
                std::memcpy(tail + tx->partial * tx->element_bytes, buffs[channel], next * tx->element_bytes);
                packet[channel] = tail;
            }
            if (tx->partial + next == tx->mtu) {
                if (!native.send_for({packet, tx->channels}, tx->mtu, tx->format, timeout))
                    return SOAPY_SDR_TIMEOUT;
                tx->partial = 0;
            } else {
                tx->partial += next;
            }
            return static_cast<int>(next);
        } catch (const std::exception& e) { return stream_error(e); }
    }

    std::vector<std::string> listFrequencies(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        return {"RF"};
    }
    SoapySDR::RangeList getFrequencyRange(int direction, size_t channel) const override
    {
        return getFrequencyRange(direction, channel, "RF");
    }
    SoapySDR::RangeList getFrequencyRange(int direction, size_t channel, const std::string& name) const override
    {
        check_channel(direction, channel);
        check_name(name, "RF");
        const auto& profile = _device->get_profile();
        const auto& f = direction == SOAPY_SDR_RX ? profile.rx_frequency_hz : profile.tx_frequency_hz;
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
            throw std::invalid_argument("U230 frequency out of range");
        const auto lo = static_cast<uint64_t>(std::round(frequency / 2) * 2);
        std::lock_guard<std::mutex> lifecycle(_lifecycle_mutex);
        apply_at_tx_packet_boundary([&] {
            if (direction == SOAPY_SDR_TX) _device->set_tx_freq(lo, channel);
            else _device->set_rx_freq(lo, channel);
        }, [&] { return getFrequency(direction, channel, name) == lo; });
    }
    double getFrequency(int direction, size_t channel) const override { return getFrequency(direction, channel, "RF"); }
    double getFrequency(int direction, size_t channel, const std::string& name) const override
    {
        check_channel(direction, channel);
        check_name(name, "RF");
        return direction == SOAPY_SDR_RX ? _device->get_rx_freq(channel) : _device->get_tx_freq(channel);
    }
    SoapySDR::RangeList getSampleRateRange(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        return {{2083334, 61440000, 1}};
    }
    double getSampleRate(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        return _device->getSampleRate();
    }
    void setSampleRate(int direction, size_t channel, double rate) override
    {
        check_channel(direction, channel);
        std::lock_guard<std::mutex> lifecycle(_lifecycle_mutex);
        apply_at_tx_packet_boundary([&] { _device->setSampleRate(rate); },
                                    [&] { return _device->getSampleRate() == rate; });
    }
    std::vector<std::string> listGains(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        return {"RF"};
    }
    SoapySDR::Range getGainRange(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        if (direction == SOAPY_SDR_TX) return {-89.75, 0, 0.25};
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
        std::lock_guard<std::mutex> lifecycle(_lifecycle_mutex);
        const auto range = getGainRange(direction, channel, name);
        if (!std::isfinite(gain) || gain < range.minimum() || gain > range.maximum())
            throw std::invalid_argument("U230 gain out of range");
        if (direction == SOAPY_SDR_RX) {
            auto* control = api::queryU230RxGainControl(*_device);
            if (!control) throw std::runtime_error("U230 RX gain control requires a matching IQTAXI library");
            (void)control->setRxGain(channel, static_cast<int32_t>(std::round(gain)));
            return;
        }
        if (_tx_mode != "rf") return; // Muted bench mode always keeps maximum attenuation.
        auto* control = api::queryU230TxAttenuationControl(*_device);
        if (!control) throw std::runtime_error("U230 TX attenuation requires a matching IQTAXI library");
        (void)control->setTxAttenuation(channel, static_cast<uint32_t>(std::round(-gain * 4)) * 250);
    }
    double getGain(int direction, size_t channel) const override { return getGain(direction, channel, "RF"); }
    double getGain(int direction, size_t channel, const std::string& name) const override
    {
        check_channel(direction, channel);
        check_name(name, "RF");
        const auto config = _caps.getRfConfiguration();
        if (direction == SOAPY_SDR_TX) return -double(config.tx_attenuation_mdB[channel]) / 1000.0;
        return config.rx_gain_db[channel];
    }
    double getBandwidth(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        const auto config = _caps.getRfConfiguration();
        return direction == SOAPY_SDR_RX ? config.rx_bandwidth_hz : config.tx_bandwidth_hz;
    }
    void setBandwidth(int direction, size_t channel, double bandwidth) override
    {
        check_channel(direction, channel);
        if (!std::isfinite(bandwidth) || bandwidth < 200000 || bandwidth > 56000000)
            throw std::invalid_argument("U230 bandwidth out of range");
        std::lock_guard<std::mutex> lifecycle(_lifecycle_mutex);
        auto config = _caps.getRfConfiguration();
        auto& selected = direction == SOAPY_SDR_RX ? config.rx_bandwidth_hz : config.tx_bandwidth_hz;
        const auto requested = static_cast<uint32_t>(std::round(bandwidth));
        if (selected == requested) return;
        selected = requested;
        apply_at_tx_packet_boundary([&] { _caps.configureRf(config); }, [] { return false; });
    }
    SoapySDR::RangeList getBandwidthRange(int direction, size_t channel) const override
    {
        check_channel(direction, channel);
        return {{200000, 56000000}};
    }

private:
    // RF changes can settle and restart TX. Serialize with the Soapy packet
    // assembler so already accepted samples keep their original RF settings.
    // The caller holds _lifecycle_mutex and writeStream never acquires it.
    template<class Change, class Unchanged>
    void apply_at_tx_packet_boundary(Change change, Unchanged unchanged)
    {
        if (_tx && _tx->active) {
            std::lock_guard<std::mutex> write(_tx->write_mutex);
            if (_tx->partial) {
                if (unchanged()) return;
                throw api::U230StateError("U230 RF change requires completing the partial TX packet");
            }
            change();
            return;
        }
        change();
    }

    static int stream_error(const std::exception& error)
    {
        SoapySDR::logf(SOAPY_SDR_ERROR, "U230 stream: %s", error.what());
        return SOAPY_SDR_STREAM_ERROR;
    }
    static int stop(const api::rx_streamer::sptr& rx)
    {
        try { rx->_stop(); }
        catch (const std::exception& e) { return stream_error(e); }
        return 0;
    }
    static int stop_tx(TxStream& tx)
    {
        if (!tx.active.exchange(false)) return 0;
        int result = 0;
        try {
            tx.streamer->set_stream_tx_stop();
            const auto& native = *api::queryU230TxStreamer(*tx.streamer);
            const auto report = native.playback_report();
            SoapySDR::logf(SOAPY_SDR_DEBUG,
                "U230 TX final session: packets=%llu samples_per_channel=%llu first=%llu last=%llu total_samples=%llu",
                static_cast<unsigned long long>(report.packets),
                static_cast<unsigned long long>(report.samples_per_channel),
                static_cast<unsigned long long>(report.first_tick),
                static_cast<unsigned long long>(report.last_tick),
                static_cast<unsigned long long>(native.total_played_samples()));
        }
        catch (const std::exception& e) { result = stream_error(e); }
        std::lock_guard<std::mutex> lock(tx.write_mutex);
        if (tx.partial) {
            SoapySDR::logf(SOAPY_SDR_ERROR, "U230 TX stopped with %zu samples per channel below one IQ packet", tx.partial);
            tx.partial = 0;
            return SOAPY_SDR_STREAM_ERROR;
        }
        return result;
    }
    void check_channel(int direction, size_t channel) const
    {
        if (channel >= getNumChannels(direction))
            throw std::invalid_argument("unsupported U230 direction or physical channel");
    }
    SoapySDR::Stream* tx_handle() const { return reinterpret_cast<SoapySDR::Stream*>(_tx.get()); }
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
    const std::string _tx_mode;
    size_t _tx_channels = 0;
    std::shared_ptr<TxStream> _tx;
    uint8_t _rx_mask = 0;
    mutable std::mutex _stream_mutex;
    std::mutex _lifecycle_mutex;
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
