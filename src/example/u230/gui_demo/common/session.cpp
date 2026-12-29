#include "session.hpp"

#include "sdr/api/DeviceCapabilities.hpp"
#include "sdr/api/U230TxStreamer.hpp"
#include "sdr/api/U230RxStreamer.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace u230::gui {
using namespace std::chrono_literals;
using namespace sdr::api;
namespace {
using Clock = std::chrono::steady_clock;
constexpr uint8_t both_channels = 3;
constexpr std::size_t packet_samples = 510;
constexpr std::size_t tx_batch = 16 * packet_samples;
constexpr std::size_t rx_batch = 12 * packet_samples;

void need(bool ok, const char* what) { if (!ok) throw std::runtime_error(what); }

struct Command { Action action; Rf rf; unsigned channel; };
struct RxView { Rf rf; uint64_t revision = 0, min_tick = 0; };

bool valid_rx_gain(int32_t gain, uint64_t lo)
{
    return gain >= (lo <= 1300000000ULL ? -1 : -3) &&
           gain <= (lo <= 1300000000ULL ? 73 : lo <= 4000000000ULL ? 71 : 62);
}

bool valid_tx_attenuation(uint32_t mdB) { return mdB <= 89750 && mdB % 250 == 0; }

const char* check_tuning(const Rf& rf, const ToneSettings& tone)
{
    if (rf.sample_rate_hz < 2083333 || rf.sample_rate_hz > 61440000)
        return "Sample rate must be 2.083334 to 61.44 MS/s";
    if (rf.rx_bandwidth_hz < 200000 || rf.rx_bandwidth_hz > 56000000 ||
        rf.tx_bandwidth_hz < 200000 || rf.tx_bandwidth_hz > 56000000)
        return "RF bandwidth must be 0.2 to 56 MHz";
    if (rf.rx_lo_hz < 70000000 || rf.rx_lo_hz > 6000000000ULL || (rf.rx_lo_hz & 1) ||
        rf.tx_lo_hz < 47000000 || rf.tx_lo_hz > 6000000000ULL || (rf.tx_lo_hz & 1))
        return "LO range: RX 70 to 6000 MHz, TX 47 to 6000 MHz (2 Hz steps)";
    if (rf.rx_port > 2 || rf.tx_port > 1) return "Invalid RF port";
    if (!valid_tones(tone, rf.sample_rate_hz)) return "Set both TX tone offsets inside the new Nyquist span first";
    return nullptr;
}
} // namespace

Rf default_rf()
{
    Rf rf;
    rf.sample_rate_hz = 15360000;
    rf.rx_bandwidth_hz = rf.tx_bandwidth_hz = 12000000;
    rf.tx_attenuation_mdB = {60000, 60000};
    return rf;
}

struct Session::Impl {
    explicit Impl(bool demo) : mock(demo)
    {
        current.mock = published.mock = mock;
        controller = std::thread([this] { loop(); });
    }
    ~Impl()
    {
        { std::lock_guard<std::mutex> lock(mutex); closing = true; }
        wake.notify_one();
        controller.join();
    }

    const bool mock;
    std::thread controller, rx_worker, tx_worker;
    std::mutex mutex;
    std::condition_variable wake;
    bool closing = false, busy = false;
    std::optional<Command> pending;
    bool reconfiguring = false;
    std::string worker_error;
    bool worker_rx_failure = false;
    ToneSettings requested_tones;
    std::shared_ptr<Frame> latest_rx, latest_tx;
    // One producer for the settings, read only on a revision change by the RX worker.
    RxView view;
    std::atomic<uint64_t> view_revision{0};
    State current, published; // current is controller-only
    std::atomic<bool> rx_active{false}, tx_active{false};
    std::atomic<int> mock_rx_failure{0};
    std::atomic<uint64_t> received{0}, accepted{0}, gaps{0}, rx_waits{0}, tx_waits{0};
    Device::sptr device;
    U230DeviceCapabilities* caps = nullptr;
    rx_streamer::sptr rx;
    tx_streamer::sptr tx;
    U230TxStreamer* native_tx = nullptr;
    U230RxStreamer* native_rx = nullptr;
    uint64_t tx_played_before_segment = 0;

    void update_view(uint64_t first_tick = 0)
    {
        std::lock_guard<std::mutex> lock(mutex);
        current.rx_frame.reset();
        latest_rx.reset();
        view = {current.applied, view.revision + 1, first_tick};
        view_revision.store(view.revision);
    }

    ToneSettings tones()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return requested_tones;
    }

    void fault(bool is_rx, const std::exception& ex)
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (worker_error.empty()) {
                worker_error = std::string(is_rx ? "RX: " : "TX: ") + ex.what();
                worker_rx_failure = is_rx;
            }
        }
        wake.notify_one();
    }

    void mailbox(std::shared_ptr<Frame>& box, std::shared_ptr<Frame> frame)
    {
        std::lock_guard<std::mutex> lock(mutex);
        box = std::move(frame);
    }

    void receive(RxView settings)
    {
        try {
            Samples raw;
            for (auto& iq : raw) iq.resize(2 * rx_batch);
            void* ptrs[]{raw[0].data(), raw[1].data()};
            auto next_display = Clock::now();
            auto last_data = next_display;
            uint64_t next_tick = 0, frame_tick = 0;
            bool have_tick = false;
            std::optional<uint64_t> hardware_generation;
            std::size_t visual_count = 0;
            Samples visual;
            for (auto& iq : visual) iq.resize(2 * fft_size);
            ToneGenerator generator;
            uint32_t seed = 1;
            while (rx_active.load()) {
                const auto& rf = settings.rf;
                int flags = 0;
                uint64_t tick = 0;
                std::size_t n = 0;
                bool restarted = false;
                if (mock) {
                    if (mock_rx_failure.load()) throw std::runtime_error("Injected RX failure");
                    std::this_thread::sleep_for(4ms);
                    n = rx_batch;
                    tick = next_tick;
                    auto tone = tones();
                    for (unsigned ch = 0; ch < 2; ++ch) {
                        const auto offset = expected_rx_offset(rf.tx_lo_hz, rf.rx_lo_hz, tone.hz[ch]);
                        tone.enabled[ch] &= tx_active.load() && std::abs(offset) < rf.sample_rate_hz / 2.0;
                        tone.hz[ch] = tone.enabled[ch] ? offset : 0.;
                        tone.amplitude[ch] *= 0.25f;
                    }
                    generator.render(raw, n, rf.sample_rate_hz, tone);
                    for (auto& chan : raw) for (auto& x : chan) {
                        seed = seed * 1664525u + 1013904223u;
                        x += static_cast<float>(int(seed >> 20) - 2048) * 0.000001f;
                    }
                } else {
                    U230RxMetadata metadata;
                    n = native_rx->recv_with_metadata(ptrs, rx_batch, flags, metadata, 10000);
                    tick = metadata.first_tick;
                    if (n) {
                        need(metadata.sample_rate_hz == rf.sample_rate_hz, "RX samples do not match configured clock");
                        restarted = hardware_generation && *hardware_generation != metadata.session_generation;
                        hardware_generation = metadata.session_generation;
                    }
                }
                if (!rx_active.load()) break;
                if (flags || (n && have_tick && (restarted || tick != next_tick))) {
                    ++gaps;
                    visual_count = 0;
                    have_tick = false;
                }
                const auto now = Clock::now();
                if (!n) {
                    ++rx_waits;
                    need(now - last_data < 1s, "no RX data for 1 s");
                    continue;
                }
                last_data = now;
                received.fetch_add(n, std::memory_order_relaxed);
                have_tick = true;
                next_tick = tick + n;
                if (settings.revision != view_revision.load()) {
                    std::lock_guard<std::mutex> lock(mutex);
                    settings = view;
                    visual_count = 0;
                    next_display = now;
                    continue;
                }
                if (flags || now < next_display || (!mock && tick < settings.min_tick)) continue;
                if (!visual_count) frame_tick = tick;
                const auto take = std::min(n, fft_size - visual_count);
                for (unsigned ch = 0; ch < 2; ++ch)
                    std::copy_n(raw[ch].begin(), 2 * take, visual[ch].begin() + 2 * visual_count);
                visual_count += take;
                if (visual_count == fft_size) {
                    auto frame = std::make_shared<Frame>();
                    frame->iq = visual;
                    frame->rf = rf;
                    frame->first_tick = frame_tick;
                    frame->rf_revision = settings.revision;
                    mailbox(latest_rx, std::move(frame));
                    visual_count = 0;
                    next_display = now + 90ms;
                }
            }
        } catch (const std::exception& e) { if (rx_active) fault(true, e); }
    }

    void transmit(uint32_t rate)
    {
        ToneGenerator generator;
        Samples raw;
        auto next_display = Clock::now(), last_data = next_display;
        try {
            while (tx_active.load()) {
                const auto setting = tones();
                generator.render(raw, tx_batch, rate, setting);
                for (std::size_t sent = 0; sent < tx_batch && tx_active.load();) {
                    std::size_t n;
                    if (mock) {
                        std::this_thread::sleep_for(4ms);
                        n = tx_batch - sent;
                    } else {
                        const void* ptrs[]{raw[0].data() + 2*sent, raw[1].data() + 2*sent};
                        n = native_tx->send_for(tx_streamer::buffs_type(ptrs, 2), tx_batch-sent,
                                                MICRORF_FORMAT_FLOAT32, 10ms);
                    }
                    const auto now = Clock::now();
                    if (!n) {
                        if (tx_active.load()) {
                            ++tx_waits;
                            need(now - last_data < 1s, "no TX queue progress for 1 s");
                        }
                        continue;
                    }
                    need(n <= tx_batch - sent && n % packet_samples == 0, "unpacketized TX submission");
                    accepted.fetch_add(n, std::memory_order_relaxed);
                    if (now >= next_display) {
                        auto frame = std::make_shared<Frame>();
                        frame->tones = setting;
                        frame->rf.sample_rate_hz = rate;
                        for (unsigned ch = 0; ch < 2; ++ch) {
                            const auto start = raw[ch].begin() + 2*sent;
                            frame->iq[ch].assign(start, start + 2*std::min(n, fft_size));
                        }
                        mailbox(latest_tx, std::move(frame));
                        next_display = now + 90ms;
                    }
                    last_data = now;
                    sent += n;
                }
            }
        } catch (const std::exception& e) { fault(false, e); }
    }

    void rf_config(Rf config)
    {
        current.rf_known = false; // no stale "muted" indicator after a failed control operation
        current.applied = mock ? config : caps->configureRf(config);
        need(current.applied.tx_enabled == config.tx_enabled, "TX enable readback mismatch");
        current.rf_known = true;
    }

    void start_rx(bool continuing = false)
    {
        if (current.rx) return;
        if (!continuing) {
            received = 0;
            gaps = 0;
            rx_waits = 0;
        }
        update_view();
        if (!mock) rx->_start();
        current.rx = true;
        ++current.rx_generation;
        rx_active = true;
        rx_worker = std::thread([this, settings = view] { receive(settings); });
    }

    void stop_rx()
    {
        if (!current.rx) return;
        rx_active = false;
        std::exception_ptr error;
        try { if (!mock) rx->_stop(); } catch (...) { error = std::current_exception(); }
        if (rx_worker.joinable()) rx_worker.join();
        current.rx = false;
        mailbox(latest_rx, {});
        current.rx_frame.reset();
        if (error) std::rethrow_exception(error);
    }

    void start_tx(bool rf_on)
    {
        if (current.tx) return;
        need(current.rf_known, "cannot start TX with unverified RF state");
        const bool had_rx = current.rx;
        if (current.applied.tx_enabled != rf_on) {
            stop_rx(); // DAC route changes require idle streamers in IQTAXI.
            auto next = current.applied;
            next.tx_enabled = rf_on;
            rf_config(next);
        }
        // Default to 2R2T even if the operator did not explicitly start RX first.
        start_rx(had_rx);
        start_tx_worker(false);
    }

    void start_tx_worker(bool continuing)
    {
        if (!continuing) {
            current.playback.reset();
            current.played_count = tx_played_before_segment = 0;
            accepted = 0;
            tx_waits = 0;
        } else {
            tx_played_before_segment = current.played_count;
        }
        current.tx_frame.reset();
        if (!mock) tx->set_stream_tx_start();
        current.tx = true;
        ++current.tx_generation;
        tx_active = true;
        tx_worker = std::thread([this, rate = current.applied.sample_rate_hz] { transmit(rate); });
    }

    void settle_tx()
    {
        if (!current.tx) return;
        tx_active = false;
        std::exception_ptr error;
        try { if (!mock) tx->set_stream_tx_stop(); } catch (...) { error = std::current_exception(); }
        if (tx_worker.joinable()) tx_worker.join();
        current.tx = false;
        mailbox(latest_tx, {});
        current.tx_frame.reset();
        if (error) std::rethrow_exception(error);
        U230TxStreamReport result;
        if (mock) {
            result.samples_per_channel = accepted.load() - tx_played_before_segment;
            result.packets = result.samples_per_channel / packet_samples;
            if (result.samples_per_channel) { result.first_tick = 1; result.last_tick = result.samples_per_channel; }
        } else {
            result = native_tx->playback_report();
        }
        current.playback = result; // Ticks apply to this segment only.
        current.played_count = tx_played_before_segment + (mock ? result.samples_per_channel :
                                                           native_tx->total_played_samples());
        need(current.played_count == accepted.load() &&
             (!result.samples_per_channel || (result.last_tick >= result.first_tick &&
                 result.last_tick - result.first_tick + 1 == result.samples_per_channel)),
             "TX playback differs from accepted samples or has discontinuous ticks");
    }

    void mute()
    {
        if ((!mock && !caps) || (current.rf_known && !current.applied.tx_enabled)) return;
        auto next = current.applied;
        next.tx_enabled = false;
        rf_config(next);
    }

    void stop_tx()
    {
        settle_tx();
        if (!current.rf_known || current.applied.tx_enabled) {
            const bool resume = current.rx;
            stop_rx();
            mute();
            if (resume) start_rx(true);
        }
    }

    void shutdown_streams(std::string& errors)
    {
        const auto record = [&](const auto& work) {
            try { work(); }
            catch (const std::exception& e) {
                if (!errors.empty()) errors += " | ";
                errors += e.what();
            }
        };
        record([&] { settle_tx(); });
        record([&] { stop_rx(); });
        record([&] { mute(); });
    }

    void release_device()
    {
        native_tx = nullptr;
        native_rx = nullptr;
        tx.reset();
        rx.reset();
        caps = nullptr;
        device.reset();
        current.connected = false;
    }

    void handle_rx_failure()
    {
        const auto append = [&](const std::exception& e) {
            if (current.error.find(e.what()) == std::string::npos) current.error += " | " + std::string(e.what());
        };
        bool tx_settled = true;
        try { settle_tx(); }
        catch (const std::exception& e) { tx_settled = false; append(e); }
        try { stop_rx(); }
        catch (const std::exception& e) { append(e); }

        auto* recovery = device ? queryU230StreamRecovery(*device) : nullptr;
        try {
            need(tx_settled, "TX settlement failed during RX recovery");
            if (mock) {
                need(mock_rx_failure.exchange(0) != 2, "Simulated RX recovery failed");
            } else {
                need(recovery != nullptr, "U230 RX recovery unavailable");
                recovery->prepareRxRestart();
            }
            mute();
            current.notice = "RX is ready to restart";
        } catch (const std::exception& e) {
            append(e);
            if (recovery && (!current.rf_known || current.applied.tx_enabled)) {
                try { recovery->muteRfTx(); }
                catch (const std::exception& mute_error) { append(mute_error); }
            }
            release_device();
            current.rf_known = false;
            current.notice = "Device disconnected after RX failure";
        }
        std::fprintf(stderr, "U230 GUI %s | %s\n", current.error.c_str(), current.notice.c_str());
    }

    void connect(Rf request)
    {
        if (current.connected) return;
        if (const auto* error = check_tuning(request, tones())) { current.error = error; return; }
        for (unsigned ch = 0; ch < 2; ++ch) {
            if (!valid_rx_gain(request.rx_gain_db[ch], request.rx_lo_hz) ||
                !valid_tx_attenuation(request.tx_attenuation_mdB[ch])) {
                current.error = "Initial RX gain or TX attenuation is out of range";
                return;
            }
        }
        if (!mock) {
            device = Device::makeDevice("U230_PCIE", "0");
            need(bool(device), "U230 not found");
            caps = queryU230Capabilities(*device);
            need(caps != nullptr, "IQTAXI U230 RF capability missing");
#ifdef _WIN32
            if (auto* recovery = queryU230StreamRecovery(*device)) recovery->prepareRxRestart();
#endif
            U230Ad9361Options options;
            options.sample_rate_hz = std::max(2083334u, request.sample_rate_hz);
            options.bandwidth_hz = request.rx_bandwidth_hz;
            options.rx_lo_hz = request.rx_lo_hz;
            options.tx_lo_hz = request.tx_lo_hz;
            caps->initializeRf(options);
            rx = device->get_rx_stream();
            tx = device->get_tx_stream();
            need(bool(rx) && bool(tx), "IQTAXI U230 streamers missing");
            native_tx = queryU230TxStreamer(*tx);
            native_rx = queryU230RxStreamer(*rx);
            need(native_tx && native_rx, "IQTAXI U230 streamer capabilities missing");
            native_tx->set_channel_mask(both_channels);
            rx->set_rx_enable_chan(both_channels);
            rx->set_sample_format(MICRORF_FORMAT_FLOAT32);
            need(tx->get_max_num_samps() == packet_samples && tx->get_num_channels() == 2,
                 "unexpected U230 2R2T packet layout");
        }
        request.tx_enabled = false;
        rf_config(request);
        current.connected = true;
    }

    void tune(const Rf& requested)
    {
        const auto before = current.applied;
        auto next = before; // Never write stale levels or change the RF-enable switch here.
        next.sample_rate_hz = requested.sample_rate_hz;
        next.rx_lo_hz = requested.rx_lo_hz;
        next.tx_lo_hz = requested.tx_lo_hz;
        next.rx_bandwidth_hz = requested.rx_bandwidth_hz;
        next.tx_bandwidth_hz = requested.tx_bandwidth_hz;
        next.rx_port = requested.rx_port;
        next.tx_port = requested.tx_port;
        if (const auto* error = check_tuning(next, tones())) {
            current.error = error;
            return;
        }

        const bool have_rx = current.rx, have_tx = current.tx;
        const bool active = have_rx || have_tx;
        if (have_tx && (next.rx_port != before.rx_port || next.tx_port != before.tx_port)) {
            current.error = "Stop TX before changing RF ports";
            return;
        }
        const bool settle = next.sample_rate_hz != before.sample_rate_hz ||
                            next.rx_bandwidth_hz != before.rx_bandwidth_hz ||
                            next.tx_bandwidth_hz != before.tx_bandwidth_hz ||
                            next.rx_port != before.rx_port || next.tx_port != before.tx_port;
        if (!settle && next.rx_lo_hz == before.rx_lo_hz && next.tx_lo_hz == before.tx_lo_hz) return;

        if (active && settle) {
            // Known clock/filter/path changes need a boundary. Keep workers and
            // counters aligned with the hardware; never generate at the old rate
            // into a restarted TX queue. Settle TX while RX is still draining.
            settle_tx();
            stop_rx();
            rf_config(next);
            if (have_rx) start_rx(true);
            if (have_tx) start_tx_worker(true);
            current.notice = "RF settings updated; active streams settled and resumed";
            return;
        }
        // Delegate LO-only tuning to IQTAXI. It can tune in place or drain and
        // restart internally when the gain table or TX calibration changes.
        const auto before_generation = !mock && active ? caps->getTimeContext().configuration_generation : 0;
        rf_config(next);
        if (!mock && active) {
            const auto after = caps->getTimeContext();
            const bool restarted = after.configuration_generation != before_generation;
            if (restarted) {
                if (have_rx) ++current.rx_generation;
                if (have_tx) ++current.tx_generation;
            }
            // A live LO change does not flush buffered RX IQ. Only label samples
            // after the post-tune FPGA tick with the new frequencies.
            if (have_rx) update_view(after.snapshot.tick);
            current.notice = restarted ? "LO updated; IQTAXI settled and resumed the streams for calibration" :
                                         "LO updated without restarting streams";
        } else {
            if (have_rx) update_view();
            current.notice = active ? "LO updated without restarting streams" : "RF settings updated";
        }
    }

    void execute(Command c)
    {
        if (c.action == Action::connect) { connect(c.rf); return; }
        if (c.action == Action::disconnect) {
            shutdown_streams(current.error);
            release_device();
            return;
        }
        if (!current.connected) { current.error = "Connect to U230 first"; return; }
        switch (c.action) {
        case Action::start_rx: start_rx(); break;
        case Action::stop_rx: stop_rx(); break;
        case Action::start_tx: start_tx(true); break;
        case Action::start_tx_muted: start_tx(false); break;
        case Action::stop_tx: stop_tx(); break;
        case Action::apply: tune(c.rf); break;
        case Action::rx_gain: {
            const auto gain = c.rf.rx_gain_db.at(c.channel);
            if (!valid_rx_gain(gain, current.applied.rx_lo_hz)) {
                current.error = "RX gain out of range for the current LO band";
                break;
            }
            if (mock) current.applied.rx_gain_db.at(c.channel) = c.rf.rx_gain_db.at(c.channel);
            else {
                const auto ctl = queryU230RxGainControl(*device);
                need(ctl != nullptr, "live RX gain capability unavailable");
                current.applied.rx_gain_db.at(c.channel) = ctl->setRxGain(c.channel, c.rf.rx_gain_db.at(c.channel));
            }
            if (current.rx) update_view(mock ? 0 : caps->getTimeContext().snapshot.tick);
            current.notice = "RX gain updated without restarting streams";
            break;
        }
        case Action::tx_attenuation:
            if (!valid_tx_attenuation(c.rf.tx_attenuation_mdB.at(c.channel))) {
                current.error = "TX attenuation must be 0 to 89.75 dB in 0.25 dB steps";
                break;
            }
            if (mock) current.applied.tx_attenuation_mdB.at(c.channel) = c.rf.tx_attenuation_mdB.at(c.channel);
            else {
                const auto ctl = queryU230TxAttenuationControl(*device);
                need(ctl != nullptr, "live TX attenuation capability unavailable");
                current.applied.tx_attenuation_mdB.at(c.channel) =
                    ctl->setTxAttenuation(c.channel, c.rf.tx_attenuation_mdB.at(c.channel));
            }
            current.notice = "TX attenuation updated without restarting streams";
            break;
        default: break;
        }
    }

    void loop()
    {
        while (true) {
            std::optional<Command> command;
            std::shared_ptr<Frame> rf_frame, tx_frame;
            std::string fault_message;
            bool rx_failure = false;
            {
                std::unique_lock<std::mutex> lock(mutex);
                wake.wait_for(lock, 20ms, [&] { return closing || pending || !worker_error.empty(); });
                if (closing) break;
                fault_message = std::exchange(worker_error, {});
                rx_failure = std::exchange(worker_rx_failure, false);
                command = std::exchange(pending, {});
                if (!fault_message.empty()) busy = true;
                if (!command && fault_message.empty()) {
                    rf_frame = std::move(latest_rx);
                    tx_frame = std::move(latest_tx);
                }
            }
            const bool has_fault = !fault_message.empty();
            if (has_fault) {
                current.error = std::move(fault_message);
                current.notice.clear();
                if (rx_failure) handle_rx_failure();
                else shutdown_streams(current.error);
                if (command && command->action == Action::disconnect) release_device();
            } else if (command) {
                current.error.clear();
                current.notice.clear();
                try { execute(*command); }
                catch (const std::exception& e) {
                    current.error = e.what();
                    if (current.connected && (command->action == Action::start_rx || command->action == Action::stop_rx))
                        handle_rx_failure();
                    else shutdown_streams(current.error);
                    if (command->action == Action::connect) release_device();
                }
            } else {
                try {
                    if (rf_frame && rf_frame->rf_revision == view_revision.load()) {
                        for (unsigned ch = 0; ch < 2; ++ch)
                            rf_frame->fft[ch] = spectrum(rf_frame->iq[ch], rf_frame->rf.sample_rate_hz);
                        current.rx_frame = std::move(rf_frame);
                    }
                    if (tx_frame) current.tx_frame = std::move(tx_frame);
                } catch (const std::exception& e) {
                    current.error = std::string("Display processing: ") + e.what();
                    shutdown_streams(current.error);
                }
            }
            current.status = current.connected ? current.rx && current.tx ? "2R2T" :
                current.rx ? "Dual RX" : current.tx ? "Dual TX" : "Connected / idle" : "Disconnected";
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (command || has_fault) busy = reconfiguring = false;
                published = current;
            }
        }
        shutdown_streams(current.error);
        release_device();
    }
};

Session::Session(bool demo) : impl_(std::make_unique<Impl>(demo)) {}
Session::~Session() = default;

bool Session::submit(Action a, const Rf& rf, unsigned channel)
{
    auto& self = *impl_;
    std::lock_guard<std::mutex> lock(self.mutex);
    if (self.busy || channel >= 2) return false;
    self.busy = true;
    self.reconfiguring = a == Action::apply;
    self.pending = Command{a, rf, channel};
    self.wake.notify_one();
    return true;
}

bool Session::set_tones(const ToneSettings& tones)
{
    auto& self = *impl_;
    std::lock_guard<std::mutex> lock(self.mutex);
    if (self.busy || !valid_tones(tones, self.published.applied.sample_rate_hz)) return false;
    self.requested_tones = tones;
    return true;
}

bool Session::inject_mock_rx_failure(bool recoverable)
{
    auto& self = *impl_;
    std::lock_guard<std::mutex> lock(self.mutex);
    if (!self.mock || self.busy || !self.published.rx) return false;
    self.mock_rx_failure = recoverable ? 1 : 2;
    return true;
}

State Session::state() const
{
    auto& self = *impl_;
    std::lock_guard<std::mutex> lock(self.mutex);
    auto state = self.published;
    state.busy = self.busy;
    state.reconfiguring = self.reconfiguring;
    state.rx_count = self.received.load();
    state.tx_count = self.accepted.load();
    state.rx_gaps = self.gaps.load();
    state.rx_waits = self.rx_waits.load();
    state.tx_waits = self.tx_waits.load();
    return state;
}
} // namespace u230::gui
