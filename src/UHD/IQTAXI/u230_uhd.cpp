#include "../../driver/U230/u230_discovery.hpp"
#include "../../driver/U230/u230_r1_rate.hpp"
#include <include/sdr/api/U230RxStreamer.hpp>
#include <include/sdr/api/DeviceCapabilities.hpp>
#include <include/sdr/api/U230TxStreamer.hpp>

#include <uhd/device.hpp>
#include <uhd/exception.hpp>
#include <uhd/property_tree.hpp>
#include <uhd/types/metadata.hpp>
#include <uhd/types/ranges.hpp>
#include <uhd/types/sensors.hpp>
#include <uhd/types/stream_cmd.hpp>
#include <uhd/types/time_spec.hpp>
#include <uhd/usrp/mboard_eeprom.hpp>
#include <uhd/usrp/subdev_spec.hpp>
#include <uhd/utils/log.hpp>
#include <uhd/utils/static.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>

namespace {
namespace api = sdr::api;
namespace u230 = sdr::driver::u230;
using uhd::device_addr_t;
using uhd::fs_path;
using uhd::meta_range_t;
using uhd::usrp::subdev_spec_t;

constexpr double min_rate = 2083334, max_rate = 61440000;
constexpr double min_bandwidth = 200000, max_bandwidth = 56000000;

constexpr std::pair<api::U230ClockSource, const char*> clock_source_names[] = {
    {api::U230ClockSource::Internal, "internal"},
    {api::U230ClockSource::GpsPps, "gpsdo"},
    {api::U230ClockSource::ExternalPps, "external_pps"},
    {api::U230ClockSource::External10MHz, "external"},
};

constexpr std::pair<api::U230PpsSource, const char*> time_source_names[] = {
    {api::U230PpsSource::Disabled, "none"},
    {api::U230PpsSource::External, "external"},
    {api::U230PpsSource::Gps, "gpsdo"},
    {api::U230PpsSource::Internal, "internal"},
};

std::string time_source_name(api::U230PpsSource source)
{
    for (const auto& entry : time_source_names) {
        if (entry.first == source) return entry.second;
    }
    throw uhd::runtime_error("U230 returned an unknown PPS source");
}

std::string clock_source_name(api::U230ClockSource source)
{
    for (const auto& entry : clock_source_names) {
        if (entry.first == source) return entry.second;
    }
    throw uhd::runtime_error("U230 returned an unknown clock source");
}

double quantize(double value, double low, double high, double step)
{
    if (!std::isfinite(value) || value < low || value > high)
        throw uhd::value_error("U230 requested RF setting is out of range");
    return std::round(value / step) * step;
}

meta_range_t rx_gain_range(uint64_t lo)
{
    if (lo <= 1300000000ULL) return meta_range_t(-1, 73, 1);
    if (lo <= 4000000000ULL) return meta_range_t(-3, 71, 1);
    return meta_range_t(-3, 62, 1);
}

long timeout_us(double seconds)
{
    const double us = seconds * 1e6;
    if (!std::isfinite(us) || us < 0 || us >= double(std::numeric_limits<long>::max()))
        throw uhd::value_error("U230 invalid streamer timeout");
    return static_cast<long>(us);
}

uhd::time_spec_t device_time(uint64_t tick, uint32_t rate)
{
    const auto seconds = tick / rate;
    if (seconds > uint64_t(std::numeric_limits<int64_t>::max()))
        throw uhd::runtime_error("U230 device time exceeds UHD's range");
    return uhd::time_spec_t(static_cast<int64_t>(seconds), double(tick % rate) / rate);
}

uint64_t device_ticks(const uhd::time_spec_t& time, uint32_t rate)
{
    if (!rate) throw uhd::runtime_error("U230 time load requires an initialized sample rate");
    const auto seconds = time.get_full_secs();
    const auto frac = time.get_frac_secs();
    if (seconds < 0 || !std::isfinite(frac) || frac < 0 || frac >= 1)
        throw uhd::value_error("U230 time must be finite and nonnegative");
    const auto ticks = __uint128_t(seconds) * rate + uint64_t(std::llround(frac * rate));
    if (ticks > std::numeric_limits<uint64_t>::max())
        throw uhd::value_error("U230 time exceeds the 64-bit FPGA tick range");
    return static_cast<uint64_t>(ticks);
}

uint32_t sample_format(const uhd::stream_args_t& args)
{
    if ((!args.otw_format.empty() && args.otw_format != "sc16") || !args.args.keys().empty())
        throw uhd::value_error("U230 wire format is sc16 with fixed packet sizing");
    if (args.cpu_format == "fc32") return MICRORF_FORMAT_FLOAT32;
    if (args.cpu_format == "sc16") return MICRORF_FORMAT_INT16;
    throw uhd::value_error("U230 CPU format must be fc32 or sc16");
}

size_t physical_channel(const uhd::usrp::subdev_spec_pair_t& spec, size_t channels)
{
    if (spec.db_name == "A" && spec.sd_name == "A") return 0;
    if (spec.db_name == "A" && spec.sd_name == "B" && channels == 2) return 1;
    throw uhd::value_error("U230 subdevices are A:A and A:B");
}

uint8_t channel_mask(const std::vector<size_t>& logical, const subdev_spec_t& spec, size_t channels)
{
    uint8_t mask = 0;
    const auto selected = logical.empty() ? std::vector<size_t>{0} : logical;
    for (auto channel : selected) {
        if (channel >= spec.size()) throw uhd::value_error("U230 channel is not in the subdevice spec");
        const uint8_t bit = 1u << physical_channel(spec[channel], channels);
        if (mask >= bit) throw uhd::value_error("U230 stream channels must be unique and in physical order");
        mask |= bit;
    }
    return mask;
}

class U230Rx;

struct Session {
    explicit Session(const device_addr_t& args)
    {
        const auto mode = args.get("tx_mode", "rf");
        const bool loop = mode == "r1_loopback";
        if (mode != "rf" && mode != "muted" && !loop)
            throw uhd::value_error("U230 tx_mode must be rf, muted or r1_loopback");
        rf = mode == "rf";
        device = api::Device::makeDevice("U230_PCIE", args.get("addr", "0"));
        caps = api::queryU230Capabilities(*device);
        rx_gain = api::queryU230RxGainControl(*device);
        tx_attenuation = api::queryU230TxAttenuationControl(*device);
        gps = api::queryU230GpsControl(*device);
        if (!caps || !rx_gain || !tx_attenuation)
            throw uhd::runtime_error("U230 UHD requires a matching IQTAXI library");
        const auto streams = caps->getStreamCapabilities();
        r1 = (streams.rx_features & 0x10000u) != 0;
        if (loop && !r1) throw uhd::value_error("R1 loopback requires R1 duplex gateware");
        if (r1) {
            // Legacy UHD defaults to RF; R1 must explicitly opt in.
            rf = rf && args.has_key("tx_mode");
            r1_duplex = streams.r1_duplex() && streams.tx_source_stop;
            if (!r1_duplex && (!streams.r1_rx_only() || rf || loop))
                throw uhd::value_error("U230 R1 RX-only requires matching gateware and tx_mode=muted");
        }
        channels = streams.paired_mask2 ? 2 : 1;
        rx_spec = tx_spec = subdev_spec_t(channels == 2 ? "A:A A:B" : "A:A");
        api::U230Ad9361Options options;
        options.sample_rate_hz = requested_rate(args.cast<double>("master_clock_rate",
            r1 ? u230::r1_max_hz : 4000000));
        options.bandwidth_hz = quantize(args.cast<double>("u230_bandwidth_hz", r1 ? max_bandwidth : 3000000),
            min_bandwidth, max_bandwidth, 1);
        // Only on a new, exclusive open. IQTAXI owns DMA settlement and
        // rejects active streams; never restart a failed live session here.
        if (auto* recovery = api::queryU230StreamRecovery(*device))
            recovery->prepareRxRestart();
        caps->initializeRf(options);
        if (r1) {
            const auto config = caps->getRfConfiguration();
            if (config.sample_rate_hz != options.sample_rate_hz || config.tx_enabled)
                throw uhd::runtime_error("R1 RF readback mismatch");
            rx_bw = config.rx_bandwidth_hz;
            // multi_usrp treats an empty TX spec as "auto-select first frontend".
            // Keep the TX1 control entry even on the original RX-only image.
            caps->setTimeNow(0);
            if (loop || rf) {
                auto* control = dynamic_cast<api::U230R1TxControl*>(device.get());
                r1_restore = api::queryU230StreamRecovery(*device);
                if (!control || !r1_restore) throw uhd::runtime_error("R1 TX control unavailable");
                control->enableR1Tx(loop ? api::U230R1Route::DigitalLoopback : api::U230R1Route::Radio);
            }
        }
    }

    ~Session()
    {
        if (pps_load) {
            try {
                const auto context = caps->getTimeContext();
                const auto& snapshot = context.snapshot;
                const auto& target = pps_load->application;
                if (context.configuration_generation == pps_load->configuration_generation &&
                    snapshot.armed && snapshot.epoch + 1u == target.epoch &&
                    snapshot.applied_count + 1u == target.applied_count)
                    caps->cancelTimeNextPps();
            } catch (const std::exception& e) { UHD_LOGGER_ERROR("IQTAXI U230") << e.what(); }
        }
        if (r1_restore) {
            try { r1_restore->muteRfTx(); }
            catch (const std::exception& e) { UHD_LOGGER_ERROR("IQTAXI U230") << e.what(); }
            return;
        }
        if (!rf) return;
        try {
            auto config = caps->getRfConfiguration();
            config.tx_enabled = false;
            config.tx_attenuation_mdB.fill(89750);
            caps->configureRf(config);
        } catch (const std::exception& e) { UHD_LOGGER_ERROR("IQTAXI U230") << e.what(); }
    }

    api::Device::sptr device;
    api::U230DeviceCapabilities* caps = nullptr;
    api::U230RxGainControl* rx_gain = nullptr;
    api::U230TxAttenuationControl* tx_attenuation = nullptr;
    api::U230GpsControl* gps = nullptr;
    api::U230StreamRecovery* r1_restore = nullptr;
    size_t channels = 0;
    bool rf = false;
    bool r1 = false, r1_duplex = false;
    double rx_bw = 0;
    meta_range_t rates() const {
        return r1 ? meta_range_t(u230::r1_min_hz, u230::r1_max_hz, u230::r1_step_hz)
                  : meta_range_t(min_rate, max_rate, 1);
    }
    double requested_rate(double hz) const {
        return r1 ? quantize(hz, u230::r1_min_hz, u230::r1_max_hz, u230::r1_step_hz)
                  : quantize(hz, min_rate, max_rate, 1);
    }
    std::mutex lifecycle;
    subdev_spec_t rx_spec, tx_spec;
    std::weak_ptr<U230Rx> rx_stream;
    bool rx_owned = false;
    bool tx_owned = false;
    uint8_t rx_mask = 0;
    uint8_t tx_mask = 0;
    std::optional<api::U230TimePlan> pps_load;
};

class U230Rx final : public uhd::rx_streamer {
public:
    U230Rx(std::shared_ptr<Session> session, uint8_t mask, uint32_t format)
        : _session(std::move(session)),
          _native(_session->device->get_rx_stream()),
          _metadata(api::queryU230RxStreamer(*_native)),
          _timed_start(api::queryU230RxTimedStart(*_native)),
          _mask(mask)
    {
        if (!_metadata) throw uhd::runtime_error("U230 UHD requires an IQTAXI RX streamer with metadata");
        _native->set_rx_enable_chan(mask);
        _native->set_sample_format(format);
        auto* realtime = dynamic_cast<api::U230RealtimeRx*>(_native.get());
        if (!realtime) throw uhd::runtime_error("U230 requires IQTAXI realtime RX");
        realtime->enable_realtime_rx();
    }

    ~U230Rx() override
    {
        try { issue_stream_cmd(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS); }
        catch (const std::exception& e) { UHD_LOGGER_ERROR("IQTAXI U230") << e.what(); }
        std::lock_guard<std::mutex> lock(_session->lifecycle);
        _native.reset();
        _session->rx_owned = false;
    }

    size_t get_num_channels() const override { return _native->get_num_channels(); }
    size_t get_max_num_samps() const override { return _native->get_request_num_samps(); }

    void post_input_action(const std::shared_ptr<uhd::rfnoc::action_info>&, size_t) override
    {
        throw uhd::value_error("U230 is not an RFNoC device");
    }

    void issue_stream_cmd(const uhd::stream_cmd_t& cmd) override
    {
        std::lock_guard<std::mutex> lock(_session->lifecycle);
        _pending_channels = 0;
        issue_stream_cmd_locked(cmd, start_tick(cmd));
    }

    void issue_channel_command(const uhd::stream_cmd_t& cmd, size_t channel)
    {
        std::lock_guard<std::mutex> lock(_session->lifecycle);
        if (!(_mask & (1u << channel)))
            throw uhd::value_error("U230 RX DSP command targets a channel outside the streamer");
        if (_mask != 3 || cmd.stream_mode == uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS) {
            _pending_channels = 0;
            issue_stream_cmd_locked(cmd, start_tick(cmd));
            return;
        }
        if (_active) throw uhd::value_error("U230 RX is already started");

        // Older GNU Radio calls multi_usrp once per DSP. A paired U230
        // stream has one hardware ARM, after both matching commands arrive.
        const auto bit = 1u << channel;
        const bool completing_pair = _pending_channels && _pending_channels != bit;
        _pending_channels = 0;
        const auto start = start_tick(cmd);
        if (!completing_pair) {
            _pending_channels = bit;
            _pending_start = start;
            return;
        }
        if (start != _pending_start)
            throw uhd::value_error("U230 paired RX commands must use the same start time");
        issue_stream_cmd_locked(cmd, start);
    }

    size_t recv(const buffs_type& buffs, size_t count, uhd::rx_metadata_t& md,
        double timeout, bool one_packet) override
    {
        const long wait = timeout_us(timeout);
        md.reset();
        if (!count) return 0;
        if (buffs.size() != get_num_channels()) throw uhd::value_error("U230 RX buffer count mismatch");
        void* buffers[2]{};
        for (size_t i = 0; i < buffs.size(); ++i) buffers[i] = buffs[i];
        api::U230RxMetadata metadata;
        int flags = 0;
        const auto received = _active ? _metadata->recv_with_metadata(buffers, count, flags, metadata, wait, one_packet) : 0;
        if (received) {
            md.fragment_offset = metadata.fragment_offset;
            md.more_fragments = metadata.more_fragments;
            if (metadata.timebase.rate_valid) {
                md.time_spec = device_time(metadata.first_tick, metadata.sample_rate_hz);
                md.has_time_spec = true;
                if (_trace_first.load() && _trace_first.exchange(false)) {
                    const auto current = _session->caps->getTimeContext();
                    std::fprintf(stderr,"U230_TIME uhd_rx first=%llu now=%llu epoch=%u rate=%u ns=%lld\n",
                        (unsigned long long)device_ticks(md.time_spec,metadata.sample_rate_hz),
                        (unsigned long long)current.snapshot.tick,current.snapshot.epoch,current.sample_rate_hz,
                        (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                }
            }
        }
        if (flags & api::RX_FIFO_FLAG_DISCONTINUITY_BEFORE)
            md.error_code = uhd::rx_metadata_t::ERROR_CODE_OVERFLOW;
        else if (!received)
            md.error_code = uhd::rx_metadata_t::ERROR_CODE_TIMEOUT;
        return received;
    }

private:
    struct TimedStart {
        uint64_t tick;
        uint32_t rate;
        uint32_t epoch;
        bool operator!=(const TimedStart& rhs) const {
            return tick != rhs.tick || rate != rhs.rate || epoch != rhs.epoch;
        }
        bool operator==(const TimedStart& rhs) const { return !(*this != rhs); }
    };

    std::optional<TimedStart> start_tick(const uhd::stream_cmd_t& cmd) const
    {
        using command = uhd::stream_cmd_t;
        if (cmd.stream_mode == command::STREAM_MODE_STOP_CONTINUOUS) return {};
        if (cmd.stream_mode != command::STREAM_MODE_START_CONTINUOUS)
            throw uhd::value_error("U230 UHD RX requires continuous streaming");
        if (cmd.stream_now) return {};
        if (!_timed_start || !_session->caps->getStreamCapabilities().timed_rx)
            throw uhd::value_error("U230 FPGA does not support timed RX");
        const auto time = _session->caps->getTimeContext();
        if (!time.rate_valid || time.snapshot.armed)
            throw uhd::value_error("U230 timed RX requires an anchored device time without a pending PPS load");
        const auto seconds = cmd.time_spec.get_full_secs();
        const auto fraction = cmd.time_spec.get_frac_secs();
        if (seconds < 0 || !std::isfinite(fraction) || fraction < 0 || fraction >= 1)
            throw uhd::value_error("invalid U230 RX start time");
        const auto rate = time.sample_rate_hz;
        const auto subsecond = static_cast<uint64_t>(std::llround(fraction * rate));
        if (static_cast<uint64_t>(seconds) > (std::numeric_limits<uint64_t>::max() - subsecond) / rate)
            throw uhd::value_error("U230 RX start time exceeds the FPGA tick range");
        const auto tick = static_cast<uint64_t>(seconds) * rate + subsecond;
        if (tick <= time.snapshot.tick || tick - time.snapshot.tick > uint64_t(rate) * 4)
            throw uhd::value_error("timed U230 RX requires a future tick within four seconds");
        return TimedStart{tick, rate, time.snapshot.epoch};
    }

    void issue_stream_cmd_locked(const uhd::stream_cmd_t& cmd, std::optional<TimedStart> start)
    {
        if (cmd.stream_mode == uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS) {
            if (!_active.exchange(false)) return;
            _session->rx_mask = 0;
            _native->_stop();
            return;
        }
        if (_active) throw uhd::value_error("U230 RX is already started");
        if (_session->tx_mask && _session->tx_mask != _mask)
            throw uhd::value_error("U230 duplex requires identical RX and TX channel masks");
        try {
            if (start) _timed_start->start_at(start->tick);
            else _native->_start();
        } catch (const std::invalid_argument& e) {
            throw uhd::value_error(e.what());
        }
        _session->rx_mask = _mask;
        const auto* trace = std::getenv("IQTAXI_U230_TIME_TRACE");
        // A full time CSR snapshot itself costs part of the first TX budget.
        _trace_first = trace && std::strcmp(trace,"full")==0;
        _active = true;
    }

    std::shared_ptr<Session> _session;
    api::rx_streamer::sptr _native;
    api::U230RxStreamer* _metadata;
    api::U230RxTimedStart* _timed_start;
    uint8_t _mask;
    unsigned _pending_channels = 0;
    std::optional<TimedStart> _pending_start;
    std::atomic<bool> _trace_first{false};
    std::atomic<bool> _active{false};
};

class U230Tx final : public uhd::tx_streamer {
public:
    U230Tx(std::shared_ptr<Session> session, uint8_t mask, uint32_t format)
        : _session(std::move(session)), _native(_session->device->get_tx_stream()),
          _control(api::queryU230TxStreamer(*_native)),
          _realtime(dynamic_cast<api::U230RealtimeTx*>(_native.get())), _mask(mask), _format(format)
    {
        if (!_control || !_realtime) throw uhd::runtime_error("U230 UHD requires a matching IQTAXI TX streamer");
        _control->set_channel_mask(mask);
        _realtime->enable_realtime_tx();
    }

    ~U230Tx() override
    {
        try { stop(); }
        catch (const std::exception& e) { UHD_LOGGER_ERROR("IQTAXI U230") << e.what(); }
        std::lock_guard<std::mutex> lock(_session->lifecycle);
        _native.reset();
        _session->tx_owned = false;
    }

    size_t get_num_channels() const override { return _native->get_num_channels(); }
    size_t get_max_num_samps() const override { return _native->get_max_num_samps(); }

    size_t send(const buffs_type& buffs, size_t count, const uhd::tx_metadata_t& md,
        double timeout) override
    {
        const auto wait = std::chrono::microseconds(timeout_us(timeout));
        if (md.eov_positions_size)
            throw uhd::value_error("U230 UHD TX does not support end-of-vector metadata");
        if (!count) {
            if (md.end_of_burst) stop();
            return 0;
        }
        if (buffs.size() != get_num_channels()) throw uhd::value_error("U230 TX buffer count mismatch");
        const void* buffers[2]{};
        for (size_t i = 0; i < buffs.size(); ++i) {
            if (!buffs[i]) throw uhd::value_error("U230 null TX buffer");
            buffers[i] = buffs[i];
        }
        uint64_t timestamp = 0;
        if (md.has_time_spec && _active) {
            timestamp = device_ticks(md.time_spec, _realtime->timed_sample_rate_hz());
        } else if (md.has_time_spec) {
            const auto context = _session->caps->getTimeContext();
            if (!context.rate_valid || !context.sample_rate_hz)
                throw uhd::value_error("U230 TX timestamp requires an initialized sample clock");
            timestamp = device_ticks(md.time_spec, context.sample_rate_hz);
            const auto* trace = std::getenv("IQTAXI_U230_TIME_TRACE");
            if (trace && (!std::strcmp(trace,"1") || !std::strcmp(trace,"full")))
                std::fprintf(stderr,"U230_TIME uhd_tx target=%llu now=%llu epoch=%u rate=%u ns=%lld\n",
                    (unsigned long long)timestamp,(unsigned long long)context.snapshot.tick,
                    context.snapshot.epoch,context.sample_rate_hz,
                    (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());
        }
        if (!_active) {
            if (md.has_time_spec) _control->set_start_tick(timestamp);
            start();
        }
        api::tx_packet_metadata metadata;
        metadata.flags_valid = true;
        metadata.has_time = md.has_time_spec;
        metadata.start_of_burst = md.start_of_burst;
        metadata.end_of_burst = md.end_of_burst;
        metadata.timestamp = timestamp;
        const auto accepted = _control->send_for_with_metadata(
            {buffers, buffs.size()}, count, _format, metadata, wait);
        _accepted += accepted;
        if (md.end_of_burst && accepted == count) stop();
        return accepted;
    }

    bool recv_async_msg(uhd::async_metadata_t&, double) override { return false; }

    void post_output_action(const std::shared_ptr<uhd::rfnoc::action_info>&, size_t) override
    {
        throw uhd::value_error("U230 is not an RFNoC device");
    }

private:
    void start()
    {
        std::lock_guard<std::mutex> lock(_session->lifecycle);
        if (_session->rx_mask && _session->rx_mask != _mask)
            throw uhd::value_error("U230 duplex requires identical RX and TX channel masks");
        // The RF path is configured at open for RF mode, but no samples are fed
        // until the first validated write.
        _native->set_stream_tx_start();
        _session->tx_mask = _mask;
        _active = true;
    }

    void stop()
    {
        if (!_active) return;
        std::lock_guard<std::mutex> lock(_session->lifecycle);
        _active = false;
        _session->tx_mask = 0;
        const auto mtu = get_max_num_samps();
        const auto expected = _accepted ? ((_accepted + mtu - 1) / mtu) * mtu : 0;
        _accepted = 0;
        _native->set_stream_tx_stop();
        if (_control->total_played_samples() != expected)
            throw uhd::runtime_error("U230 TX playback differs from accepted samples");
        const auto* trace = std::getenv("IQTAXI_U230_TIME_TRACE");
        if (trace && (!std::strcmp(trace,"1") || !std::strcmp(trace,"full"))) {
            const auto r = _control->playback_report();
            std::fprintf(stderr,"U230_TIME tx_verified first=%llu last=%llu played=%llu\n",
                (unsigned long long)r.first_tick,(unsigned long long)r.last_tick,(unsigned long long)r.samples_per_channel);
        }
    }

    std::shared_ptr<Session> _session;
    api::tx_streamer::sptr _native;
    api::U230TxStreamer* _control;
    api::U230RealtimeTx* _realtime;
    uint8_t _mask;
    uint32_t _format;
    bool _active = false;
    uint64_t _accepted = 0;
};

class U230Device final : public uhd::device {
public:
    explicit U230Device(const device_addr_t& args) : _session(std::make_shared<Session>(args))
    {
        _type = uhd::device::USRP;
        _tree = uhd::property_tree::make();
        const fs_path board = "/mboards/0";
        _tree->create<std::string>("/name").set("IQTAXI U230 PCIe");
        _tree->create<std::string>(board / "name").set("U230");
        uhd::usrp::mboard_eeprom_t id;
        id["name"] = "U230";
        id["product"] = "U230";
        id["serial"] = ""; // No hardware serial is available from GET_INFO.
        _tree->create<uhd::usrp::mboard_eeprom_t>(board / "eeprom").set(id);
        if (args.has_key("build_id")) _tree->create<std::string>(board / "fpga_version").set(args["build_id"]);
        _tree->create<bool>(board / "auto_tick_rate").set(false);
        _tree->create<meta_range_t>(board / "tick_rate/range").set(_session->rates());
        rate_property(board / "tick_rate");
        add_clock_source(board, args);
        add_time_source(board, args);
        if (_session->gps) {
            _tree->create<uhd::sensor_value_t>(board / "sensors/gps_gprmc")
                .set_publisher([s = _session] {
                    const auto rmc = s->gps->readGpsRmc();
                    return uhd::sensor_value_t("GPS RMC", rmc.empty() ? "unavailable" : rmc, "");
                });
        }
        _tree->create<uhd::time_spec_t>(board / "time/now")
            .set_publisher([s = _session] {
                std::lock_guard<std::mutex> lock(s->lifecycle);
                auto context = s->caps->getTimeContext();
                if (!context.rate_valid && context.sample_rate_hz && !context.snapshot.armed &&
                    !s->rx_mask && !s->tx_mask) {
                    // Initialize a timebase at the current rate. Ticks accumulated
                    // before RF init or a rate change have no common time unit.
                    s->caps->setTimeNow(0);
                    context = s->caps->getTimeContext();
                }
                if (!context.rate_valid || !context.sample_rate_hz)
                    throw uhd::runtime_error("U230 device time requires an idle read after a rate change");
                return device_time(context.snapshot.tick, context.sample_rate_hz);
            }).set_coercer([s = _session](const uhd::time_spec_t& value) {
                std::lock_guard<std::mutex> lock(s->lifecycle);
                const auto rate = s->caps->getTimeContext().sample_rate_hz;
                const auto ticks = device_ticks(value, rate);
                s->caps->setTimeNow(ticks);
                s->pps_load.reset();
                return device_time(ticks, rate);
            });
        _tree->create<uhd::time_spec_t>(board / "time/pps")
            .set_publisher([s = _session] {
                std::lock_guard<std::mutex> lock(s->lifecycle);
                const auto context = s->caps->getTimeContext();
                if (!context.rate_valid || !context.sample_rate_hz)
                    throw uhd::runtime_error("U230 PPS time requires a valid device time epoch");
                if (!context.snapshot.last_pps_valid)
                    throw uhd::runtime_error("No PPS observed for the selected U230 source");
                return device_time(context.snapshot.last_pps_tick, context.sample_rate_hz);
            }).set_coercer([s = _session](const uhd::time_spec_t& value) {
                std::lock_guard<std::mutex> lock(s->lifecycle);
                const auto context = s->caps->getTimeContext();
                if (context.snapshot.source == api::U230PpsSource::Disabled)
                    throw uhd::value_error("Select a U230 PPS source before setting time at PPS");
                const auto ticks = device_ticks(value, context.sample_rate_hz);
                s->pps_load = s->caps->armTimeNextPps(ticks);
                return device_time(ticks, context.sample_rate_hz);
            });
        for (const auto direction : {"rx", "tx"}) add_direction(board, direction);

        if (_session->r1) return; // R1 initialization already selected MGC and the requested route.
        // IQTAXI selects manual RX gain in configureRf, not initializeRf.
        // A muted receiver may set gain before its first rate or LO change.
        auto config = _session->caps->getRfConfiguration();
        config.tx_enabled = _session->rf;
        config.tx_attenuation_mdB.fill(89750);
        _session->caps->configureRf(config);
    }

    uhd::rx_streamer::sptr get_rx_stream(const uhd::stream_args_t& args) override
    {
        std::lock_guard<std::mutex> lock(_session->lifecycle);
        if (_session->rx_owned) throw uhd::runtime_error("U230 already has an RX streamer");
        const auto mask = channel_mask(args.channels, _session->rx_spec, _session->channels);
        auto stream = std::make_shared<U230Rx>(_session, mask, sample_format(args));
        _session->rx_stream = stream;
        _session->rx_owned = true;
        return stream;
    }

    uhd::tx_streamer::sptr get_tx_stream(const uhd::stream_args_t& args) override
    {
        std::lock_guard<std::mutex> lock(_session->lifecycle);
        if (_session->r1 && !_session->r1_duplex) throw uhd::value_error("U230 R1 is RX-only");
        if (_session->tx_owned) throw uhd::runtime_error("U230 already has a TX streamer");
        const auto mask = channel_mask(args.channels, _session->tx_spec, _session->channels);
        auto stream = std::make_shared<U230Tx>(_session, mask, sample_format(args));
        _session->tx_owned = true;
        return stream;
    }

    bool recv_async_msg(uhd::async_metadata_t&, double) override { return false; }

private:
    void add_time_source(const fs_path& board, const device_addr_t& args)
    {
        const auto session = _session;
        _tree->create<std::vector<std::string>>(board / "time_source/options")
            .set_publisher([session] {
                std::lock_guard<std::mutex> lock(session->lifecycle);
                std::vector<std::string> names;
                for (const auto source : session->caps->getTimeSources())
                    names.push_back(time_source_name(source));
                return names;
            });
        auto& property = _tree->create<std::string>(board / "time_source/value");
        property.set_publisher([session] {
            std::lock_guard<std::mutex> lock(session->lifecycle);
            return time_source_name(session->caps->getTimeSource());
        }).set_coercer([session](const std::string& name) {
            std::lock_guard<std::mutex> lock(session->lifecycle);
            const auto sources = session->caps->getTimeSources();
            const auto selected = std::find_if(sources.begin(), sources.end(),
                [&name](api::U230PpsSource source) { return time_source_name(source) == name; });
            if (selected == sources.end())
                throw uhd::value_error("Unsupported U230 PPS source: " + name);
            if (session->caps->getTimeSource() != *selected)
                session->caps->setTimeSource(*selected);
            return name;
        });
        if (args.has_key("time_source")) property.set(args["time_source"]);
    }

    void add_clock_source(const fs_path& board, const device_addr_t& args)
    {
        const auto session = _session;
        _tree->create<std::vector<std::string>>(board / "clock_source/options")
            .set_publisher([session] {
                std::lock_guard<std::mutex> lock(session->lifecycle);
                std::vector<std::string> names;
                for (const auto source : session->caps->getClockSources())
                    names.push_back(clock_source_name(source));
                return names;
            });
        auto& property = _tree->create<std::string>(board / "clock_source/value");
        property.set_publisher([session] {
            std::lock_guard<std::mutex> lock(session->lifecycle);
            return clock_source_name(session->caps->getClockSource());
        }).set_coercer([session](const std::string& name) {
            std::lock_guard<std::mutex> lock(session->lifecycle);
            const auto sources = session->caps->getClockSources();
            const auto selected = std::find_if(sources.begin(), sources.end(),
                [&name](api::U230ClockSource source) { return clock_source_name(source) == name; });
            if (selected == sources.end())
                throw uhd::value_error("Unsupported U230 clock source: " + name);
            session->caps->setClockSource(*selected);
            return name;
        });
        if (args.has_key("clock_source")) property.set(args["clock_source"]);
    }

    void rate_property(const fs_path& path)
    {
        _tree->create<double>(path).set_publisher([s = _session] { return s->device->getSampleRate(); })
            .set_coercer([s = _session](double value) {
                std::lock_guard<std::mutex> lock(s->lifecycle);
                const auto requested = s->requested_rate(value);
                auto config = s->caps->getRfConfiguration();
                if (config.sample_rate_hz == requested) return requested;
                config.sample_rate_hz = requested;
                const auto applied = s->caps->configureRf(config);
                if (std::getenv("IQTAXI_U230_TIME_TRACE"))
                    std::fprintf(stderr, "U230_RF_RATE rate=%u rx_bw=%u tx_bw=%u\n",
                        applied.sample_rate_hz, applied.rx_bandwidth_hz, applied.tx_bandwidth_hz);
                return static_cast<double>(applied.sample_rate_hz);
            });
    }

    void add_direction(const fs_path& board, const std::string& direction)
    {
        const bool tx = direction == "tx";
        const auto s = _session;
        const size_t channels = s->channels;
        const auto defaults = tx ? s->tx_spec : s->rx_spec;
        const auto subdev = board / (direction + "_subdev_spec");
        _tree->create<subdev_spec_t>(subdev).set_publisher([s, tx] {
            std::lock_guard<std::mutex> lock(s->lifecycle);
            return tx ? s->tx_spec : s->rx_spec;
        }).set_coercer([s, tx, defaults](const subdev_spec_t& value) {
                std::lock_guard<std::mutex> lock(s->lifecycle);
                const auto spec = value.empty() ? defaults : value;
                std::vector<size_t> logical;
                for (size_t i = 0; i < spec.size(); ++i) logical.push_back(i);
                channel_mask(logical, spec, s->channels);
                // Only a different mapping invalidates an open streamer's mask.
                const auto& current = tx ? s->tx_spec : s->rx_spec;
                if (spec == current) return spec;
                if (tx ? s->tx_owned : s->rx_owned)
                    throw uhd::value_error("U230 subdevice selection requires closing the streamer");
                (tx ? s->tx_spec : s->rx_spec) = spec;
                return spec;
            });
        _tree->create<std::vector<size_t>>(board / (direction + "_chan_dsp_mapping"))
            .set_publisher([s, tx, channels] {
                std::lock_guard<std::mutex> lock(s->lifecycle);
                std::vector<size_t> mapping;
                for (const auto& spec : (tx ? s->tx_spec : s->rx_spec))
                    mapping.push_back(physical_channel(spec, channels));
                return mapping;
            });
        const auto codec = board / (direction + "_codecs") / "A";
        // UHD's probe prints the codec subtree whenever it exists.
        _tree->create<std::string>(codec / "name").set(tx ? "AD9361 DAC" : "AD9361 ADC");
        _tree->create<int>(codec / "gains");
        for (size_t channel = 0; channel < channels; ++channel) {
            const auto dsp = board / (direction + "_dsps") / channel;
            if (!tx) {
                _tree->create<uhd::stream_cmd_t>(dsp / "stream_cmd")
                    .add_coerced_subscriber([s, channel](const uhd::stream_cmd_t& cmd) {
                        std::shared_ptr<U230Rx> stream;
                        {
                            std::lock_guard<std::mutex> lock(s->lifecycle);
                            stream = s->rx_stream.lock();
                        }
                        if (!stream) throw uhd::value_error("U230 RX command requires an open streamer");
                        stream->issue_channel_command(cmd, channel);
                    });
            }
            _tree->create<meta_range_t>(dsp / "rate/range").set(s->rates());
            rate_property(dsp / "rate/value");
            _tree->create<meta_range_t>(dsp / "freq/range").set(meta_range_t(0.0, 0.0));
            _tree->create<double>(dsp / "freq/value").set(0).set_coercer([](double offset) {
                // UHD AUTO writes the difference between LO readback and
                // target here. Report zero DSP and preserve the real RF LO.
                if (!std::isfinite(offset) || std::abs(offset) > api::u230_max_lo_residual_hz)
                    throw uhd::value_error("U230 does not support DSP frequency offsets: requested "
                        + std::to_string(offset) + " Hz");
                return 0.0;
            });
            const auto fe = board / "dboards" / "A" / (direction + "_frontends") / (channel ? "B" : "A");
            add_frontend(fe, tx, channel);
        }
    }

    void add_frontend(const fs_path& fe, bool tx, size_t channel)
    {
        const auto s = _session;
        _tree->create<std::string>(fe / "name").set(tx && s->r1 && !s->r1_duplex ? "U230 TX disabled (R1 RX-only)" : "U230 AD9361");
        _tree->create<std::string>(fe / "connection").set("IQ");
        const std::string antenna = tx ? "TX" : "RX";
        _tree->create<std::vector<std::string>>(fe / "antenna/options").set({antenna});
        _tree->create<std::string>(fe / "antenna/value").set(antenna).set_coercer([antenna](const std::string& value) {
            if (value != antenna) throw uhd::value_error("U230 UHD uses the default RF port");
            return antenna;
        });
        const auto& profile = s->device->get_profile();
        const auto band = tx ? profile.tx_frequency_hz : profile.rx_frequency_hz;
        _tree->create<meta_range_t>(fe / "freq/range").set(meta_range_t(band.minimum, band.maximum, band.step));
        _tree->create<double>(fe / "freq/value").set_publisher([s, tx, channel] {
            return tx ? s->device->get_tx_freq(channel) : s->device->get_rx_freq(channel);
        }).set_coercer([s, tx, band](double value) {
            std::lock_guard<std::mutex> lock(s->lifecycle);
            const auto hz = quantize(value, band.minimum, band.maximum, band.step);
            auto config = s->caps->getRfConfiguration();
            if (tx && s->r1 && !s->rf) throw uhd::value_error("U230 R1 TX LO requires explicit RF mode");
            auto& lo = tx ? config.tx_lo_hz : config.rx_lo_hz;
            if (lo == hz) return hz;
            lo = hz;
            const auto applied = s->caps->configureRf(config);
            if (s->r1 && std::getenv("IQTAXI_U230_TIME_TRACE"))
                std::fprintf(stderr, "U230_R1_TUNE lo=%llu gain=%d rate=%u active=%d\n",
                    (unsigned long long)applied.rx_lo_hz, applied.rx_gain_db[0],
                    applied.sample_rate_hz, int(s->rx_mask != 0));
            return static_cast<double>(tx ? applied.tx_lo_hz : applied.rx_lo_hz);
        });
        _tree->create<meta_range_t>(fe / "bandwidth/range").set(s->r1 ?
            meta_range_t(s->rx_bw, s->rx_bw) : meta_range_t(min_bandwidth, max_bandwidth, 1));
        _tree->create<double>(fe / "bandwidth/value").set_publisher([s, tx] {
            const auto config = s->caps->getRfConfiguration();
            return tx ? config.tx_bandwidth_hz : config.rx_bandwidth_hz;
        }).set_coercer([s, tx](double value) {
            std::lock_guard<std::mutex> lock(s->lifecycle);
            auto config = s->caps->getRfConfiguration();
            auto& bw = tx ? config.tx_bandwidth_hz : config.rx_bandwidth_hz;
            const auto requested = quantize(value, min_bandwidth, max_bandwidth, 1);
            if (bw == requested) return requested;
            bw = requested;
            const auto applied = s->caps->configureRf(config);
            return static_cast<double>(tx ? applied.tx_bandwidth_hz : applied.rx_bandwidth_hz);
        });
        const auto gain = fe / "gains/RF";
        _tree->create<meta_range_t>(gain / "range").set_publisher([s, tx, channel] {
            if (tx) return s->rf ? meta_range_t(-89.75, 0, 0.25) : meta_range_t(-89.75, -89.75);
            return rx_gain_range(s->device->get_rx_freq(channel));
        });
        _tree->create<double>(gain / "value").set_publisher([s, tx, channel] {
            const auto config = s->caps->getRfConfiguration();
            return tx ? -double(config.tx_attenuation_mdB[channel]) / 1000.0 : double(config.rx_gain_db[channel]);
        }).set_coercer([s, tx, channel](double value) -> double {
            std::lock_guard<std::mutex> lock(s->lifecycle);
            if (!tx) {
                if (!std::isfinite(value)) throw uhd::value_error("U230 RX gain must be finite");
                const auto current = s->caps->getRfConfiguration();
                const auto range = rx_gain_range(current.rx_lo_hz);
                // A named gain slider may still use the previous band's range.
                const auto requested = quantize(std::clamp(value, range.start(), range.stop()),
                    range.start(), range.stop(), range.step());
                if (current.rx_gain_db[channel] == static_cast<int32_t>(requested))
                    return requested;
                const auto applied = s->rx_gain->setRxGain(channel, requested);
                if (s->r1 && std::getenv("IQTAXI_U230_TIME_TRACE"))
                    std::fprintf(stderr, "U230_R1_GAIN gain=%d active=%d\n", int(applied), int(s->rx_mask != 0));
                return applied;
            }
            if (!s->rf) {
                if (!std::isfinite(value)) throw uhd::value_error("U230 muted TX gain must be finite");
                return -89.75;
            }
            const auto mdB = uint32_t(-quantize(value, -89.75, 0, 0.25) * 1000);
            const auto applied = s->tx_attenuation->setTxAttenuation(channel, mdB);
            return -double(applied) / 1000.0;
        });
    }

    std::shared_ptr<Session> _session;
};

uhd::device_addrs_t find_u230(const device_addr_t& hint)
{
    // Bare uhd_usrp_probe supplies an empty hint. Bare uhd_find_devices
    // supplies only find_all=1. Both can discover the local FPGA at ID 0.
    const bool unfiltered = hint.size() == 0
        || (hint.size() == 1 && hint.get("find_all", "") == "1");
    if (!unfiltered && hint.get("type", "") != "u230") return {};
    if (uhd::separate_device_addr(hint).size() != 1) return {};
    if (hint.get("product", "U230") != "U230" || hint.get("name", "U230") != "U230"
        || !hint.get("serial", "").empty()) return {};
    const auto result = u230::probe(hint.get("addr", "0"));
    if (result.status != u230::probe_status::available) {
        UHD_LOGGER_DEBUG("IQTAXI U230") << "Discovery: " << result.error;
        return {};
    }
    device_addr_t device;
    device["type"] = "u230";
    device["addr"] = result.info.addr;
    device["name"] = "U230";
    device["product"] = "U230";
    std::ostringstream version;
    version << "0x" << std::hex << result.info.build_id;
    device["build_id"] = version.str();
    return {device};
}

uhd::device::sptr make_u230(const device_addr_t& args)
{
    return std::make_shared<U230Device>(args);
}

UHD_STATIC_BLOCK(register_iqtaxi_u230)
{
    uhd::device::register_device(&find_u230, &make_u230, uhd::device::USRP);
}
} // namespace
