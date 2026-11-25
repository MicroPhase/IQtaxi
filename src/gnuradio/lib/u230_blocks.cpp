#include <gnuradio/iqtaxi/u230_blocks.h>
#include <gnuradio/io_signature.h>
#include <pmt/pmt.h>
#include "include/sdr/api/DeviceCapabilities.hpp"
#include "include/sdr/api/U230RxStreamer.hpp"
#include "include/sdr/api/U230TxStreamer.hpp"
#if IQTAXI_GR_U230
#include "src/driver/U230/u230_discovery.hpp"
#endif

#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <system_error>
#include <cmath>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace gr {
namespace iqtaxi {
namespace {
namespace api = sdr::api;
using namespace std::chrono_literals;

unsigned channels(unsigned mask)
{
    if (mask < 1 || mask > 3)
        throw std::invalid_argument("U230 channel mask must be 1, 2, or 3");
    return mask == 3 ? 2 : 1;
}

unsigned physical_port(unsigned mask, unsigned port)
{
    if (port >= channels(mask))
        throw std::invalid_argument("U230 port is not enabled");
    return mask == 2 ? 1 : port;
}

double checked(double value, double min, double max, const char* message)
{
    if (!std::isfinite(value) || value < min || value > max)
        throw std::invalid_argument(message);
    return value;
}

struct settings {
    explicit settings(unsigned mask) : mask(mask) { (void)channels(mask); }
    const unsigned mask;
    uint32_t rate = 0;
    uint32_t applied_rate = 0;
    uint64_t lo = 0;
    uint64_t applied_lo = 0;
    uint32_t bandwidth = 3000000;
    std::array<int32_t, 2> gains{{20, 20}};
    std::array<uint32_t, 2> attenuation{{89750, 89750}};
    bool rf = false;

    void tune(double sample_rate, double frequency, double min_frequency, double bw)
    {
        const auto r = checked(sample_rate, 2083334, 61440000, "U230 sample rate out of range");
        if (std::floor(r) != r)
            throw std::invalid_argument("U230 sample rate must be an integer");
        const auto f = checked(frequency, min_frequency, 6e9, "U230 center frequency out of range");
        const auto b = checked(bw, 200000, 56000000, "U230 RX bandwidth out of range");
        rate = static_cast<uint32_t>(r);
        lo = 2 * std::llround(f / 2);
        bandwidth = std::llround(b);
    }
};

class session
{
public:
    explicit session(std::string address) : address(std::move(address)) {}

    void attach(bool tx, const std::shared_ptr<settings>& config)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (device || !requested[tx].expired())
            throw std::runtime_error("U230 supports one RX Source and one TX Sink per FPGA ID");
        if (const auto peer = requested[!tx].lock())
            verify_pair(*config, *peer);
        requested[tx] = config;
    }

    void open()
    {
        if (rx_stream || tx_stream)
            return;
        const auto rx = requested[0].lock();
        const auto tx = requested[1].lock();
        if (rx && tx)
            verify_pair(*rx, *tx);
        const auto& common = rx ? *rx : *tx;
        const bool initialize = !device;
        if (initialize) {
            device = api::Device::makeDevice("U230_PCIE", address);
            if (!device || !api::queryU230Capabilities(*device)) {
                device.reset();
                throw std::runtime_error("failed to open IQTAXI U230 FPGA " + address);
            }
        }
        auto& caps = *api::queryU230Capabilities(*device);
        try {
            // Check the required stream interfaces before enabling any RF TX path.
            if (rx) rx_stream = device->get_rx_stream();
            if (tx) tx_stream = device->get_tx_stream();
            if (initialize) {
                api::U230Ad9361Options options;
                options.sample_rate_hz = common.rate;
                options.bandwidth_hz = common.bandwidth;
                if (rx) options.rx_lo_hz = rx->lo;
                if (tx) options.tx_lo_hz = tx->lo;
                caps.initializeRf(options);
            }
            auto config = caps.getRfConfiguration();
            config.sample_rate_hz = common.rate;
            config.rx_bandwidth_hz = common.bandwidth;
            config.tx_enabled = tx && tx->rf;
            if (rx) {
                config.rx_lo_hz = rx->lo;
                config.rx_gain_db = rx->gains;
            }
            if (tx) {
                config.tx_lo_hz = tx->lo;
                config.tx_bandwidth_hz = tx->applied_rate ? tx->bandwidth : common.bandwidth;
                config.tx_attenuation_mdB = tx->attenuation;
            }
            const auto applied = caps.configureRf(config);
            if (rx) {
                // Establish an epoch before the first direction starts if a
                // retained session changed rates or the device is new.
                try {
                    if (!caps.getTimeContext().rate_valid) caps.setTimeNow(0);
                } catch (const std::system_error& e) {
                    if (e.code() != std::errc::operation_not_supported) throw;
                }
            }
            if (rx && applied.rx_bandwidth_hz != rx->bandwidth)
                throw std::runtime_error("U230 RF readback differs from flowgraph settings");
            if (rx) {
                rx->applied_lo = applied.rx_lo_hz;
                rx->applied_rate = applied.sample_rate_hz;
            }
            if (tx) {
                tx->applied_lo = applied.tx_lo_hz;
                tx->applied_rate = applied.sample_rate_hz;
                tx->bandwidth = applied.tx_bandwidth_hz;
            }
        } catch (...) {
            close_if_idle();
            throw;
        }
    }

    void configure_tuning(double rate, double rx_lo, double tx_lo, double rx_bw, double tx_bw)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto rx = requested[0].lock();
        const auto tx = requested[1].lock();
        if (!device || !rx || !tx || !active[0] || !active[1])
            throw std::runtime_error("U230 tuning requires the running duplex flowgraph");

        settings new_rx = *rx;
        settings new_tx = *tx;
        new_rx.tune(rate, rx_lo, 70e6, rx_bw);
        new_tx.tune(rate, tx_lo, 47e6, tx_bw);
        auto& caps = *api::queryU230Capabilities(*device);
        auto request = caps.getRfConfiguration();
        request.sample_rate_hz = new_rx.rate;
        request.rx_lo_hz = new_rx.lo;
        request.tx_lo_hz = new_tx.lo;
        request.rx_bandwidth_hz = new_rx.bandwidth;
        request.tx_bandwidth_hz = new_tx.bandwidth;
        const auto applied = caps.configureRf(request);
        rx->rate = tx->rate = new_rx.rate;
        rx->lo = new_rx.lo;
        tx->lo = new_tx.lo;
        rx->bandwidth = applied.rx_bandwidth_hz;
        tx->bandwidth = applied.tx_bandwidth_hz;
        rx->applied_rate = applied.sample_rate_hz;
        rx->applied_lo = applied.rx_lo_hz;
        tx->applied_lo = applied.tx_lo_hz;
        tx->applied_rate = applied.sample_rate_hz;
    }

    void close_if_idle()
    {
        if (!device || active[0] || active[1])
            return;
        rx_stream.reset();
        tx_stream.reset();
        if (retain_rf)
            return;
        auto closing = std::move(device);
        auto& caps = *api::queryU230Capabilities(*closing);
        if (const auto tx = requested[1].lock(); tx && tx->rf) {
            auto config = caps.getRfConfiguration();
            config.tx_enabled = false;
            caps.configureRf(config);
        }
    }

    bool can_configure_idle() const
    {
        return !device || (retain_rf && !active[0] && !active[1]);
    }

    std::mutex mutex;
    bool retain_rf = false;
    bool active[2]{};
    api::Device::sptr device;
    api::rx_streamer::sptr rx_stream;
    api::tx_streamer::sptr tx_stream;

private:
    static void verify_pair(const settings& rx, const settings& tx)
    {
        if (rx.mask != tx.mask || rx.rate != tx.rate)
            throw std::invalid_argument("U230 RX and TX require matching channel masks and sample rates");
    }

    const std::string address;
    std::weak_ptr<settings> requested[2];
};

std::shared_ptr<session> acquire_session(const std::string& addr)
{
#if IQTAXI_GR_U230
    static std::mutex mutex;
    static std::map<std::string, std::weak_ptr<session>> sessions;
    const auto address = sdr::driver::u230::normalize_address(addr);
    std::lock_guard<std::mutex> lock(mutex);
    auto& entry = sessions[address];
    auto shared = entry.lock();
    if (!shared) {
        shared = std::make_shared<session>(address);
        entry = shared;
    }
    return shared;
#else
    throw std::runtime_error("IQTAXI was built without U230 PCIe support");
#endif
}

io_signature::sptr iq_ports(unsigned mask)
{
    const auto count = channels(mask);
    return io_signature::make(count, count, sizeof(gr_complex));
}

void report_error(const char* operation, const std::exception& error)
{
    std::cerr << "IQTAXI U230 " << operation << ": " << error.what() << '\n';
}

class rx_impl final : public u230_rx_source
{
public:
    rx_impl(const std::string& addr, double rate, double lo, unsigned mask,
            double gain, double gain_ch1, double bw)
        : gr::sync_block("IQTAXI U230 RX", io_signature::make(0, 0, 0), iq_ports(mask)),
          shared(acquire_session(addr)), config(std::make_shared<settings>(mask))
    {
        config->tune(rate, lo, 70e6, bw);
        config->gains[physical_port(mask, 0)] = gain_db(gain);
        if (mask == 3) config->gains[1] = gain_db(gain_ch1);
        shared->attach(false, config);
        // Allow display snapshots and leave room for scheduler bursts.
        set_min_output_buffer(262144);
    }

    void configure_idle(double rate, double lo, double bandwidth) override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (!shared->can_configure_idle()) throw std::runtime_error("Stop the U230 flowgraph before changing RX RF settings");
        config->tune(rate, lo, 70e6, bandwidth);
    }

    void configure_tuning(double rate, double rx_lo, double tx_lo,
                          double rx_bandwidth, double tx_bandwidth) override
    {
        shared->configure_tuning(rate, rx_lo, tx_lo, rx_bandwidth, tx_bandwidth);
    }

    void retain_rf_for_retune(bool enable) override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (enable && (!shared->device || !shared->active[0] || !shared->active[1]))
            throw std::runtime_error("U230 retuning requires running RX and TX blocks");
        shared->retain_rf = enable;
        if (!enable)
            shared->close_if_idle();
    }

    bool set_gain(double gain) override { return set_port_gain(0, gain); }
    bool set_gain_ch1(double gain) override { return set_port_gain(1, gain); }
    uint64_t received_samples() const override { return received.load(std::memory_order_relaxed); }
    uint64_t rx_gaps() const override { return gaps.load(std::memory_order_relaxed); }
    bool failed() const override { return error; }
    uint32_t applied_sample_rate() const override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        return config->applied_rate;
    }

    uint64_t applied_center_freq() const override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        return config->applied_lo;
    }

    bool start() override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        error = false;
        received = 0;
        gaps = 0;
        have_tick = false;
        gap_pending = false;
        time_pending = true;
        try {
            shared->open();
            stream = shared->rx_stream;
            metadata_stream = api::queryU230RxStreamer(*stream);
            stream->set_rx_enable_chan(config->mask);
            stream->set_sample_format(MICRORF_FORMAT_FLOAT32);
            stream->_start();
            shared->active[0] = true;
            return true;
        } catch (const std::exception& e) {
            report_error("RX start", e);
            stream.reset();
            try { shared->close_if_idle(); }
            catch (const std::exception& close) { report_error("close", close); }
            error = true;
            return false;
        }
    }

    bool stop() override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (!stream) return !error;
        try { stream->_stop(); }
        catch (const std::exception& e) { report_error("RX stop", e); error = true; }
        stream.reset();
        shared->active[0] = false;
        try { shared->close_if_idle(); }
        catch (const std::exception& e) { report_error("close", e); error = true; }
        return !error;
    }

    int work(int count, gr_vector_const_void_star&, gr_vector_void_star& out) override
    {
        if (!stream) return WORK_DONE;
        try {
            // Retry gap notifications immediately. A zero return from an
            // inputless block can make the GNU Radio scheduler sleep.
            for (unsigned attempt = 0; attempt < 4; ++attempt) {
                int flags = 0;
                api::U230RxMetadata metadata;
                const auto n = metadata_stream ?
                    metadata_stream->recv_with_metadata(out.data(), count, flags, metadata, 20000) :
                    stream->recv_from_fifo_ticks(out.data(), count, flags, metadata.first_tick, 20000);
                const auto tick = metadata.first_tick;
                if (flags || (n && have_tick && tick != next_tick)) {
                    if (gaps.fetch_add(1, std::memory_order_relaxed) == 0)
                        std::cerr << (flags ? "IQTAXI U230 RX sample discontinuity\n"
                                            : "IQTAXI U230 RX sample timestamp discontinuity\n");
                    have_tick = false;
                    gap_pending = true;
                    time_pending = true;
                }
                if (n) {
                    // An explicit gap notification can carry no samples. Mark
                    // the first item that is actually delivered after it.
                    if (gap_pending) {
                        static const auto key = pmt::intern("iqtaxi_rx_gap");
                        const auto first_tick = pmt::from_uint64(tick);
                        for (size_t port = 0; port < out.size(); ++port)
                            add_item_tag(port, nitems_written(port), key, first_tick);
                        gap_pending = false;
                    }
                    if (time_pending && metadata.timebase.rate_valid) {
                        static const auto key = pmt::intern("rx_time");
                        const auto rate = metadata.sample_rate_hz;
                        const auto time = pmt::make_tuple(pmt::from_uint64(tick / rate),
                                                          pmt::from_double(double(tick % rate) / rate));
                        for (size_t port = 0; port < out.size(); ++port)
                            add_item_tag(port, nitems_written(port), key, time);
                        time_pending = false;
                    }
                    next_tick = tick + n;
                    have_tick = true;
                    received.fetch_add(n, std::memory_order_relaxed);
                }
                if (n || !flags) return static_cast<int>(n);
            }
            return 0;
        } catch (const std::exception& e) {
            report_error("RX work", e);
            error = true;
            return WORK_DONE;
        }
    }

private:
    static int32_t gain_db(double gain)
    {
        return std::lround(checked(gain, -128, 127, "invalid U230 RX gain"));
    }

    bool set_port_gain(unsigned port, double gain)
    {
        try {
            const auto physical = physical_port(config->mask, port);
            auto applied = gain_db(gain);
            std::lock_guard<std::mutex> lock(shared->mutex);
            if (shared->device) {
                auto* control = api::queryU230RxGainControl(*shared->device);
                if (!control) throw std::runtime_error("U230 online RX gain is unavailable");
                applied = control->setRxGain(physical, applied);
            }
            config->gains[physical] = applied;
            return true;
        } catch (const std::exception& e) {
            // A Qt slider callback must return to the event loop so the
            // flowgraph can still stop and settle both DMA directions.
            report_error("RX gain", e);
            return false;
        }
    }

    const std::shared_ptr<session> shared;
    const std::shared_ptr<settings> config;
    api::rx_streamer::sptr stream;
    api::U230RxStreamer* metadata_stream = nullptr;
    std::atomic<uint64_t> received{0}, gaps{0};
    std::atomic<bool> error{false};
    uint64_t next_tick = 0;
    bool have_tick = false;
    bool gap_pending = false, time_pending = true;
};

class tx_impl final : public u230_tx_sink
{
public:
    tx_impl(const std::string& addr, double rate, double lo, unsigned mask,
            double attenuation, double attenuation_ch1, const std::string& mode)
        : gr::sync_block("IQTAXI U230 TX", iq_ports(mask), io_signature::make(0, 0, 0)),
          shared(acquire_session(addr)), config(std::make_shared<settings>(mask)),
          packet_samples(1020 / channels(mask))
    {
        if (mode != "muted" && mode != "rf")
            throw std::invalid_argument("U230 TX mode must be muted or rf");
        config->rf = mode == "rf";
        config->tune(rate, lo, 47e6, 3000000);
        const auto first = physical_port(mask, 0);
        config->attenuation[first] = attenuation_mdB(attenuation);
        if (mask == 3) config->attenuation[1] = attenuation_mdB(attenuation_ch1);
        if (!config->rf) config->attenuation.fill(89750);
        set_output_multiple(packet_samples);
        shared->attach(true, config);
    }

    void configure_idle(double rate, double lo) override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (!shared->can_configure_idle()) throw std::runtime_error("Stop the U230 flowgraph before changing TX RF settings");
        config->tune(rate, lo, 47e6, config->bandwidth);
    }

    uint64_t accepted_samples() const override { return accepted.load(std::memory_order_relaxed); }
    uint64_t played_samples() const override { return played.load(std::memory_order_relaxed); }
    bool failed() const override { return error; }
    bool set_attenuation(double db) override { return set_port_attenuation(0, db); }
    bool set_attenuation_ch1(double db) override { return set_port_attenuation(1, db); }
    bool rf_enabled() const override { return config->rf; }
    uint64_t applied_center_freq() const override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        return config->applied_lo;
    }

    bool start() override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        error = false;
        accepted = 0;
        played = 0;
        try {
            shared->open();
            stream = shared->tx_stream;
            native = api::queryU230TxStreamer(*stream);
            if (!native) throw std::runtime_error("native TX streamer is unavailable");
            native->set_channel_mask(config->mask);
            if (stream->get_max_num_samps() != packet_samples)
                throw std::runtime_error("unexpected native TX packet size");
            stream->set_stream_tx_start();
            shared->active[1] = true;
            return true;
        } catch (const std::exception& e) {
            report_error("TX start", e);
            native = nullptr;
            stream.reset();
            try { shared->close_if_idle(); }
            catch (const std::exception& close) { report_error("close", close); }
            error = true;
            return false;
        }
    }

    bool stop() override
    {
        std::lock_guard<std::mutex> lock(shared->mutex);
        if (!stream) return !error;
        try {
            stream->set_stream_tx_stop();
            if (accepted_samples()) {
                played = native->total_played_samples();
                if (played_samples() != accepted_samples())
                    throw std::runtime_error("FPGA playback count differs from accepted samples");
            }
        } catch (const std::exception& e) { report_error("TX stop", e); error = true; }
        native = nullptr;
        stream.reset();
        shared->active[1] = false;
        try { shared->close_if_idle(); }
        catch (const std::exception& e) { report_error("close", e); error = true; }
        return !error;
    }

    int work(int count, gr_vector_const_void_star& in, gr_vector_void_star&) override
    {
        if (!native) return WORK_DONE;
        try {
            const auto whole = static_cast<unsigned>(count) / packet_samples * packet_samples;
            if (!whole) return 0;
            const auto n = native->send_for({in.data(), channels(config->mask)}, whole,
                                            MICRORF_FORMAT_FLOAT32, 20ms);
            // Queue backpressure keeps the same GNU Radio items for retry.
            accepted.fetch_add(n, std::memory_order_relaxed);
            return static_cast<int>(n);
        } catch (const std::exception& e) {
            report_error("TX work", e);
            error = true;
            return WORK_DONE;
        }
    }

private:
    static uint32_t attenuation_mdB(double attenuation)
    {
        const auto db = checked(attenuation, 0, 89.75, "invalid U230 TX attenuation");
        return 250 * std::lround(db * 4);
    }

    bool set_port_attenuation(unsigned port, double attenuation)
    {
        try {
            const auto physical = physical_port(config->mask, port);
            auto applied = attenuation_mdB(attenuation);
            std::lock_guard<std::mutex> lock(shared->mutex);
            if (!config->rf) return false;
            if (shared->device) {
                auto* control = api::queryU230TxAttenuationControl(*shared->device);
                if (!control) throw std::runtime_error("U230 online TX attenuation is unavailable");
                applied = control->setTxAttenuation(physical, applied);
            }
            config->attenuation[physical] = applied;
            return true;
        } catch (const std::exception& e) {
            report_error("TX attenuation", e);
            return false;
        }
    }

    const std::shared_ptr<session> shared;
    const std::shared_ptr<settings> config;
    const unsigned packet_samples;
    api::tx_streamer::sptr stream;
    api::U230TxStreamer* native = nullptr;
    std::atomic<uint64_t> accepted{0}, played{0};
    std::atomic<bool> error{false};
};
} // namespace

u230_rx_source::sptr u230_rx_source::make(const std::string& addr, double rate, double lo,
                                         unsigned mask, double gain, double gain_ch1, double bandwidth)
{
    return gnuradio::get_initial_sptr(new rx_impl(addr, rate, lo, mask, gain, gain_ch1, bandwidth));
}

u230_tx_sink::sptr u230_tx_sink::make(const std::string& addr, double rate, double lo,
                                     unsigned mask, double attenuation, double attenuation_ch1,
                                     const std::string& mode)
{
    return gnuradio::get_initial_sptr(new tx_impl(addr, rate, lo, mask, attenuation, attenuation_ch1, mode));
}

} // namespace iqtaxi
} // namespace gr
