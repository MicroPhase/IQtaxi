#include <uhd/usrp/multi_usrp.hpp>
#include <uhd/exception.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <type_traits>

namespace {
void check(bool ok, const char* why)
{
    if (!ok) throw std::runtime_error(why);
}

void near(double actual, double expected, double tolerance)
{
    if (std::abs(actual - expected) > tolerance)
        throw std::runtime_error("readback " + std::to_string(actual)
            + " expected " + std::to_string(expected));
}

template<class Call> void rejected(Call call)
{
    try { call(); }
    catch (const uhd::value_error&) { return; }
    throw std::runtime_error("unsupported request was not rejected");
}

void check_clock_source(uhd::usrp::multi_usrp& radio)
{
    const auto current = radio.get_clock_source(0);
    const auto sources = radio.get_clock_sources(0);
    check(std::find(sources.begin(), sources.end(), "internal") != sources.end(),
        "missing internal clock source");
    check(std::find(sources.begin(), sources.end(), current) != sources.end(),
        "current clock source is not in the options list");
    radio.set_clock_source(current, 0);
    rejected([&] { radio.set_clock_source("invalid-u230-reference", 0); });
    if (std::find(sources.begin(), sources.end(), "external") == sources.end())
        rejected([&] { radio.set_clock_source("external", 0); });
    check(radio.get_clock_source(0) == current, "clock source readback changed unexpectedly");
    std::cout << "PASS UHD clock source=" << current << " options=";
    for (const auto& source : sources) std::cout << ' ' << source;
    std::cout << '\n';
}

void check_device_time(uhd::usrp::multi_usrp& radio)
{
    const auto before = radio.get_time_now();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto elapsed = (radio.get_time_now() - before).get_real_secs();
    check(elapsed > 0.015 && elapsed < 0.25, "U230 device clock did not advance at the sample rate");
    std::cout << "PASS UHD device time delta=" << elapsed << " s\n";
}

void check_gqrx_tuning(uhd::usrp::multi_usrp& radio)
{
    radio.set_rx_rate(61440000);
    radio.set_rx_bandwidth(56000000);
    for (double hz : {5843000000., 5844000000., 5843000000.5, 5843000000.}) {
        const auto result = radio.set_rx_freq(hz, 0);
        near(result.actual_dsp_freq, 0, 0);
        near(result.actual_rf_freq, hz, 5);
        near(radio.get_rx_freq(0), result.actual_rf_freq, 0);
        near(radio.get_rx_freq(1), result.actual_rf_freq, 0);
        std::cout << "RX target=" << std::fixed << hz << " actual=" << result.actual_rf_freq
                  << " residual=" << result.target_dsp_freq << " dsp=" << result.actual_dsp_freq << '\n';
    }
    const auto tx = radio.set_tx_freq(5843000000., 0);
    near(tx.actual_dsp_freq, 0, 0);
    near(tx.actual_rf_freq, 5843000000., 5);
    near(radio.get_tx_freq(0), tx.actual_rf_freq, 0);
    uhd::tune_request_t shift(5842000000.);
    shift.rf_freq_policy = uhd::tune_request_t::POLICY_NONE;
    rejected([&]{ radio.set_rx_freq(shift, 0); });
    rejected([&]{ radio.set_tx_freq(shift, 0); });
    std::cout << "PASS UHD Gqrx RFPLL readback and unsupported DSP shift\n";
}

void check_live_gain(uhd::usrp::multi_usrp& radio)
{
    const std::string gain = "RF";
    // Gqrx can set gain before a tune, including when rate and bandwidth
    // match the muted device defaults and won't trigger reconfiguration.
    radio.set_rx_rate(4000000, 0);
    radio.set_rx_bandwidth(3000000, 0);
    const auto initial = radio.get_rx_gain(gain, 0) == 21 ? 22 : 21;
    radio.set_rx_gain(initial, gain, 0);
    near(radio.get_rx_gain(gain, 0), initial, 0);
    radio.set_rx_freq(1860000000, 0);
    radio.set_rx_gain(-3, gain, 0);
    radio.set_rx_gain(69, gain, 1);
    near(radio.get_rx_gain(gain, 0), -3, 0);
    near(radio.get_rx_gain(gain, 1), 69, 0);

    uhd::stream_args_t args("fc32", "sc16");
    args.channels = {0};
    auto rx = radio.get_rx_stream(args);
    const auto spec = radio.get_rx_subdev_spec();
    radio.set_rx_subdev_spec(spec);
    radio.set_rx_subdev_spec(uhd::usrp::subdev_spec_t{});
    rejected([&] { radio.set_rx_subdev_spec(uhd::usrp::subdev_spec_t("A:B")); });
    check(radio.get_rx_subdev_spec() == spec, "open stream changed mapping");
    (void)radio.get_time_now();
    uhd::stream_cmd_t start(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
    start.stream_now = true;
    rx->issue_stream_cmd(start);
    std::vector<std::complex<float>> samples(rx->get_max_num_samps());
    const auto receive = [&] {
        for (unsigned i = 0; i < 5; ++i) {
            uhd::rx_metadata_t md;
            if (rx->recv(samples.data(), samples.size(), md, 0.4) != 0) return;
        }
        throw std::runtime_error("no RX samples after gain or LO update");
    };
    uhd::rx_metadata_t before, after;
    const auto n = rx->recv(samples.data(), samples.size(), before, 1.0, true);
    check(n && before.has_time_spec && before.error_code == uhd::rx_metadata_t::ERROR_CODE_NONE,
          "initial RX packet missing");
    radio.set_rx_subdev_spec(spec);
    radio.set_rx_rate(4000000, 0);
    radio.set_rx_bandwidth(3000000, 0);
    radio.set_rx_freq(1860000000, 0);
    radio.set_rx_gain(-3, gain, 0);
    check(rx->recv(samples.data(), samples.size(), after, 1.0, true) && after.has_time_spec &&
          after.error_code == uhd::rx_metadata_t::ERROR_CODE_NONE &&
          after.time_spec.to_ticks(4000000) == before.time_spec.to_ticks(4000000) + int64_t(n),
          "reapplying RX settings interrupted reception");
    radio.set_rx_bandwidth(2500000, 0);
    near(radio.get_rx_bandwidth(0), 2500000, 0);
    receive();
    radio.set_rx_freq(106512000, 0);
    near(radio.get_rx_gain(gain, 0), -1, 0);
    near(radio.get_rx_gain(gain, 1), 69, 0);
    receive();
    // A named gain control can retain the slider limits from the previous LO.
    radio.set_rx_gain(-3, gain, 0);
    near(radio.get_rx_gain(gain, 0), -1, 0);
    radio.set_rx_gain(73, gain, 0);
    near(radio.get_rx_gain(gain, 0), 73, 0);

    radio.set_rx_freq(4500000000, 0);
    near(radio.get_rx_gain(gain, 0), 62, 0);
    near(radio.get_rx_gain(gain, 1), 62, 0);
    receive();
    radio.set_rx_gain(73, gain, 0);
    near(radio.get_rx_gain(gain, 0), 62, 0);
    radio.set_rx_gain(20, gain, 0);
    near(radio.get_rx_gain(gain, 0), 20, 0);
    near(radio.get_rx_gain(gain, 1), 62, 0);
    near(radio.get_tx_gain(0), -89.75, 0);
    near(radio.get_tx_gain(1), -89.75, 0);
    receive();
    rx->issue_stream_cmd(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS);
    std::cout << "PASS UHD live RX gain, per-channel cross-band carryover and stale gain range\n";
}

void check_pps_time(uhd::usrp::multi_usrp& radio, const std::string& source)
{
    const auto previous = radio.get_time_source(0);
    const auto sources = radio.get_time_sources(0);
    check(std::find(sources.begin(), sources.end(), source) != sources.end(),
        "requested PPS source is missing");
    rejected([&] { radio.set_time_source("invalid-u230-pps", 0); });
    rejected([&] { radio.set_time_now(uhd::time_spec_t(-1.0), 0); });
    radio.set_time_now(uhd::time_spec_t(123.25), 0);
    const auto now = radio.get_time_now(0).get_real_secs();
    check(now >= 123.25 && now < 123.5, "immediate UHD time load did not apply");
    radio.set_time_source("none", 0);
    rejected([&] { radio.set_time_next_pps(uhd::time_spec_t(10.0), 0); });
    radio.set_time_source(source, 0);
    check(radio.get_time_source(0) == source, "UHD PPS source did not apply");

    const auto wait_pps = [&](const auto& matches) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
        while (std::chrono::steady_clock::now() < deadline) {
            try {
                const auto value = radio.get_time_last_pps(0);
                if (matches(value)) return value;
            } catch (const uhd::runtime_error&) {} // A source needs its first edge.
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        throw std::runtime_error("timed out waiting for UHD last PPS on " + source);
    };

    (void)wait_pps([](const auto&) { return true; });
    const uhd::time_spec_t target(1700000000, 0.125);
    radio.set_time_next_pps(target, 0);
    const auto loaded = wait_pps([&](const auto& value) { return value == target; });
    const auto next = wait_pps([&](const auto& value) { return value > loaded; });
    near((next - loaded).get_real_secs(), 1.0, 0.005);
    radio.set_time_source(previous, 0);
    std::cout << "PASS UHD PPS source=" << source << " loaded="
              << loaded.get_full_secs() << '+' << loaded.get_frac_secs()
              << " next delta=" << (next - loaded).get_real_secs() << " s\n";
}

void check_pps_cancel_on_close(uhd::usrp::multi_usrp::sptr radio)
{
    const auto previous = radio->get_time_source(0);
    radio->set_time_source("external", 0); // Test fixture leaves the external input unconnected.
    radio->set_time_now(uhd::time_spec_t(0.0));
    radio->set_time_next_pps(uhd::time_spec_t(1700000000.0));
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    check(radio->get_time_now().get_real_secs() < 10.0,
        "unexpected external PPS during missing-input test");
    radio.reset();

    auto reopened = uhd::usrp::multi_usrp::make("type=u230,addr=0,tx_mode=muted");
    reopened->set_time_source(previous, 0);
    reopened->set_time_now(uhd::time_spec_t(1.0));
    check(reopened->get_time_now().get_real_secs() < 2.0, "time write failed after PPS cancel");
    std::cout << "PASS UHD PPS missing external pulse and cancellation on close\n";
}

void check_timed_rx(uhd::usrp::multi_usrp& radio, bool legacy, bool delay_setup = false)
{
    radio.set_rx_subdev_spec(uhd::usrp::subdev_spec_t("A:A A:B"));
    radio.set_rx_rate(7680000, 0);
    const double rate = radio.get_rx_rate(0);
    uhd::stream_args_t args("fc32", "sc16");
    args.channels = {0, 1};
    auto rx = radio.get_rx_stream(args);
    std::array<std::complex<float>, 16> left{}, right{};
    void* outputs[]{left.data(), right.data()};
    const uhd::rx_streamer::buffs_type buffers(outputs, 2);
    using command = uhd::stream_cmd_t;
    const auto issue = [&](const command& cmd) {
        if (legacy) {
            radio.issue_stream_cmd(cmd, 0);
            radio.issue_stream_cmd(cmd, 1);
        } else {
            rx->issue_stream_cmd(cmd);
        }
    };
    const command stop(command::STREAM_MODE_STOP_CONTINUOUS);
    command start(command::STREAM_MODE_START_CONTINUOUS);
    start.stream_now = false;
    start.time_spec = radio.get_time_now();
    rejected([&] { issue(start); });
    start.time_spec = radio.get_time_now() + uhd::time_spec_t(5.0);
    rejected([&] { issue(start); });
    if (legacy) {
        start.time_spec = radio.get_time_now() + uhd::time_spec_t(1.0);
        radio.issue_stream_cmd(start, 0);
        start.time_spec += uhd::time_spec_t(0.1);
        rejected([&] { radio.issue_stream_cmd(start, 1); });
    }
    if (delay_setup) {
        start.time_spec = radio.get_time_now() + uhd::time_spec_t(0.2);
        rejected([&] { issue(start); });
    }
    start.time_spec = radio.get_time_now() + uhd::time_spec_t(1.0);
    issue(start);
    bool rate_rejected = false;
    try { radio.set_rx_rate(15360000, 0); }
    catch (const std::runtime_error& e) {
        rate_rejected = std::string(e.what()).find("timed RX start") != std::string::npos;
    }
    check(rate_rejected && radio.get_rx_rate(0) == rate,
          "rate change must preserve the pending timed RX start");
    uhd::rx_metadata_t metadata;
    check(rx->recv(buffers, left.size(), metadata, 0.01, true) == 0 &&
          metadata.error_code == uhd::rx_metadata_t::ERROR_CODE_TIMEOUT,
          "RX delivered samples before the requested tick");
    issue(stop);
    start.time_spec = radio.get_time_now() + uhd::time_spec_t(0.15);
    issue(start);
    check(rx->recv(buffers, left.size(), metadata, 1.0, true) == left.size() &&
          metadata.error_code == uhd::rx_metadata_t::ERROR_CODE_NONE && metadata.has_time_spec &&
          metadata.time_spec.to_ticks(rate) == start.time_spec.to_ticks(rate),
          "timed RX did not deliver the exact requested first sample");
    issue(stop);
    std::cout << "PASS UHD timed 2R RX legacy=" << legacy << " first_tick="
              << metadata.time_spec.to_ticks(rate) << " delayed_setup=" << delay_setup << '\n';
}

template<class Scalar> void run(uhd::usrp::multi_usrp& radio, size_t channels, bool second = false,
    bool legacy_rx = false)
{
    const uhd::usrp::subdev_spec_t spec(second ? "A:B" : "A:A A:B");
    radio.set_rx_subdev_spec(spec);
    radio.set_tx_subdev_spec(spec);
    radio.set_rx_rate(7680000, 0);
    radio.set_rx_freq(1860000000, 0);
    radio.set_tx_freq(1860000000, 0);
    radio.set_rx_bandwidth(5000000, 0);
    radio.set_tx_bandwidth(4000000, 0);
    radio.set_rx_gain(20, 0);
    if (!second) radio.set_rx_gain(23, 1);
    near(radio.get_rx_gain(0), 20, 0);
    if (!second) near(radio.get_rx_gain(1), 23, 0);
    near(radio.get_tx_gain(0), -89.75, 0);

    uhd::stream_args_t args(std::is_same_v<Scalar, int16_t> ? "sc16" : "fc32", "sc16");
    args.channels = channels == 1 ? std::vector<size_t>{0} : std::vector<size_t>{0, 1};
    auto rx = radio.get_rx_stream(args);
    auto tx = radio.get_tx_stream(args);
    check(rx->get_num_channels() == channels && tx->get_num_channels() == channels,
        "unexpected streamer channel count");
    const auto packet = tx->get_max_num_samps();
    std::array<std::vector<std::complex<Scalar>>, 2> buffers;
    for (auto& buffer : buffers) buffer.resize(packet * 32);
    void* outputs[]{buffers[0].data(), buffers[1].data()};
    const auto zeros = buffers;
    const void* inputs[]{zeros[0].data(), zeros[1].data()};
    const uhd::rx_streamer::buffs_type output_buffers(outputs, channels);
    const uhd::tx_streamer::buffs_type input_buffers(inputs, channels);
    using cmd = uhd::stream_cmd_t;
    cmd start(cmd::STREAM_MODE_START_CONTINUOUS);
    start.stream_now = false;
    rejected([&] { rx->issue_stream_cmd(start); });
    rejected([&] { rx->issue_stream_cmd(cmd(cmd::STREAM_MODE_NUM_SAMPS_AND_DONE)); });
    uhd::tx_metadata_t tx_md;
    tx_md.has_time_spec = true;
    rejected([&] { tx->send(input_buffers, packet, tx_md, 0.1); });
    tx_md.has_time_spec = false;
    // IQTAXI accepts partial writes. Complete the first packet, then force
    // padding of a second one; UHD verifies the native playback total on EOB.
    check(tx->send(input_buffers, packet - 1, tx_md, 0.1) == packet - 1,
        "partial TX prefix rejected");
    uhd::tx_metadata_t tail;
    tail.end_of_burst = true;
    check(tx->send(input_buffers, 2, tail, 0.1) == 2, "partial TX EOB rejected");

    start.stream_now = true;
    const auto issue_rx = [&](const cmd& command) {
        if (legacy_rx) radio.issue_stream_cmd(command, 0);
        else rx->issue_stream_cmd(command);
    };
    const auto time_before_start = radio.get_time_now(); // Anchors an idle device at this rate.
    issue_rx(start);
    if (legacy_rx) {
        uhd::rx_metadata_t meta;
        const size_t prefix = packet / 4;
        check(rx->recv(output_buffers, prefix, meta, 2.0, true) == prefix
                && meta.error_code == uhd::rx_metadata_t::ERROR_CODE_NONE
                && meta.fragment_offset == 0 && meta.more_fragments && meta.has_time_spec
                && meta.time_spec >= time_before_start,
            "expected first RX packet fragment");
        const auto first_fragment_time = meta.time_spec;
        check(rx->recv(output_buffers, 2 * packet, meta, 2.0, true) == packet - prefix
                && meta.error_code == uhd::rx_metadata_t::ERROR_CODE_NONE
                && meta.fragment_offset == prefix && !meta.more_fragments && meta.has_time_spec,
            "expected final RX packet fragment without crossing a packet boundary");
        near((meta.time_spec - first_fragment_time).get_real_secs(),
             double(prefix) / radio.get_rx_rate(0), 1e-10);
        check(rx->recv(output_buffers, 2 * packet, meta, 2.0, true) == packet
                && meta.error_code == uhd::rx_metadata_t::ERROR_CODE_NONE
                && meta.fragment_offset == 0 && !meta.more_fragments,
            "expected exactly one complete RX packet");
    }
    std::atomic<bool> done{false};
    std::exception_ptr tx_error;
    std::atomic<size_t> sent{0};
    std::thread sender([&] {
        try {
            while (!done)
                sent.fetch_add(tx->send(input_buffers, packet * 32, tx_md, 0.1), std::memory_order_relaxed);
            uhd::tx_metadata_t stop;
            stop.end_of_burst = true;
            tx->send(input_buffers, 0, stop, 0.1);
        } catch (...) { tx_error = std::current_exception(); }
    });
    size_t received = 0;
    unsigned gaps = 0;
    try {
        bool valid_time = true;
        const auto read = [&] {
            uhd::rx_metadata_t meta;
            const auto n = rx->recv(output_buffers, packet * 8, meta, 0.1, legacy_rx);
            if (meta.error_code == uhd::rx_metadata_t::ERROR_CODE_OVERFLOW) ++gaps;
            else if (meta.error_code != uhd::rx_metadata_t::ERROR_CODE_TIMEOUT)
                check(meta.error_code == uhd::rx_metadata_t::ERROR_CODE_NONE, "unexpected RX error");
            if (n) check(meta.has_time_spec == valid_time, "unexpected RX time validity");
            received += n;
        };
        const auto run_for = [&](std::chrono::milliseconds time) {
            const auto end = std::chrono::steady_clock::now() + time;
            while (std::chrono::steady_clock::now() < end) read();
        };
        run_for(std::chrono::milliseconds(150));
        const auto before = received;
        check(before > 0, "no samples before reconfiguration");
        radio.set_rx_gain(22, 0);
        radio.set_rx_freq(1861000000, 0);
        radio.set_tx_freq(1862000000, 0);
        radio.set_rx_bandwidth(4500000, 0);
        radio.set_rx_rate(15360000, 0);
        valid_time = false;
        near(radio.get_rx_freq(0), 1861000000, 2);
        near(radio.get_tx_freq(0), 1862000000, 2);
        near(radio.get_rx_bandwidth(0), 4500000, 0);
        near(radio.get_rx_gain(0), 22, 0);
        near(radio.get_tx_rate(0), 15360000, 0);
        const auto sent_at_resume = sent.load(std::memory_order_relaxed);
        run_for(std::chrono::milliseconds(250));
        check(received > before && gaps > 0, "expected RX resume and a gap report");
        check(sent > sent_at_resume, "TX did not resume after reconfiguration");
        done = true;
        sender.join();
        if (tx_error) std::rethrow_exception(tx_error);
        check(sent > 0, "no accepted TX samples");
        issue_rx(cmd(cmd::STREAM_MODE_STOP_CONTINUOUS));
        const auto before_reopen = radio.get_time_now();
        issue_rx(start);
        uhd::rx_metadata_t reopened;
        check(rx->recv(output_buffers, packet, reopened, 2.0, true) == packet &&
              reopened.has_time_spec && reopened.time_spec >= before_reopen,
              "reopened RX did not use the newly anchored epoch");
        issue_rx(cmd(cmd::STREAM_MODE_STOP_CONTINUOUS));
    } catch (...) {
        done = true;
        if (sender.joinable()) sender.join();
        throw;
    }
    const auto mask = second ? 2 : channels == 1 ? 1 : 3;
    std::cout << "PASS UHD " << channels << "R" << channels << "T mask=" << mask << " RX=" << received
              << " TX settled=" << sent << " RX gaps=" << gaps << '\n';
}
} // namespace

int main(int argc, char** argv)
{
    try {
        auto radio = uhd::usrp::multi_usrp::make("type=u230,addr=0,tx_mode=muted");
        check(radio->get_rx_num_channels() == 2 && radio->get_tx_num_channels() == 2,
            "expected two physical channels");
        check_clock_source(*radio);
        if (argc == 2 && std::string(argv[1]) == "--gps-rmc") {
            const auto sensors = radio->get_mboard_sensor_names(0);
            check(std::find(sensors.begin(), sensors.end(), "gps_gprmc") != sensors.end(),
                "missing GPS RMC sensor");
            const auto sensor = radio->get_mboard_sensor("gps_gprmc", 0);
            check(sensor.value == "unavailable" || (!sensor.value.empty() && sensor.value.front() == '$'),
                "unexpected GPS RMC sensor value");
            std::cout << "PASS UHD GPS RMC sensor=" << sensor.value << '\n';
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--time-only") {
            check_device_time(*radio);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--clock-only") return 0;
        if (argc == 2 && std::string(argv[1]) == "--gqrx-tuning") {
            check_gqrx_tuning(*radio);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--live-gain-only") {
            check_live_gain(*radio);
            return 0;
        }
        if (argc == 3 && std::string(argv[1]) == "--pps-time") {
            check_pps_time(*radio, argv[2]);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--pps-cancel-on-close") {
            check_pps_cancel_on_close(std::move(radio));
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--timed-rx-delayed-setup") {
            check_timed_rx(*radio, false, true);
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--timed-rx-only") {
            check_timed_rx(*radio, false);
            check_timed_rx(*radio, true);
            return 0;
        }
        run<int16_t>(*radio, 1, false, true);
        run<float>(*radio, 1, true, true);
        run<float>(*radio, 2);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL UHD U230: " << error.what() << '\n';
        return 1;
    }
}
