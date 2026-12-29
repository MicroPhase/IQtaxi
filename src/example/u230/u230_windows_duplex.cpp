#include "U230/u230_ad9361_controller.hpp"
#include "U230/u230_iq_protocol.hpp"
#include "U230/u230_windows_control.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using namespace sdr::driver::u230;
using clock_type = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr uint32_t rate = 61440000;
constexpr uint32_t lo = 1850000000;
constexpr unsigned iq_packet_bytes = 4096;
constexpr unsigned packet_ticks = 510;
constexpr unsigned slots = 16;
constexpr unsigned batch = 256;
constexpr unsigned preroll = 8192;
constexpr unsigned tx_preload = 32;
constexpr unsigned tx_packets = 16384;
constexpr unsigned rx_packets = tx_packets + 2 * preroll;
constexpr uint32_t tx_bank = axi_stream_base + 0x100;
constexpr double pi = 3.14159265358979323846;

class board {
public:
    windows_control device{0};

    uint32_t access(uint8_t target, uint32_t address, uint16_t opcode, uint32_t value = 0)
    {
        request input{};
        input.target = target;
        input.address = address;
        input.opcode = opcode;
        input.seq = ++sequence;
        input.args[0] = value;
        const auto reply = device.transact(input, 1000);
        if (reply.status || reply.values[1] || reply.values[2] || reply.values[3] ||
            (opcode == opcode_write32 && reply.values[0] != value))
            throw protocol_error("U230 register access address=" + std::to_string(address) +
                                 " status=" + std::to_string(reply.status));
        return reply.values[0];
    }

    uint32_t read(uint32_t address) { return access(target_axi, address, opcode_read32); }
    void write(uint32_t address, uint32_t value) { access(target_axi, address, opcode_write32, value); }
    void spi(uint16_t address, uint8_t value) { access(target_spi, address, opcode_write32, value); }

    void command(uint32_t bank, uint32_t opcode)
    {
        const auto seq = read(bank + 0x40) + 1;
        write(bank + 0x3c, opcode);
        const auto deadline = clock_type::now() + 500ms;
        while (read(bank + 0x44) != seq) {
            if (clock_type::now() >= deadline)
                throw protocol_error("U230 stream command was not acknowledged");
            std::this_thread::sleep_for(1ms);
        }
        if (bank == axi_stream_base && opcode != 6 && read(bank + 0x48))
            throw protocol_error("U230 RX stream command failed");
    }

    uint64_t read64(uint32_t low, uint32_t high)
    {
        const auto lower = read(low);
        return lower | (uint64_t(read(high)) << 32);
    }

private:
    uint32_t sequence = 0;
};

void report_stream_status(board& b)
{
    b.command(axi_stream_base, 6);
    b.command(tx_bank, 6);
    std::cout << "STREAM_STATUS rx_status=" << b.read(axi_stream_base + 8)
              << " rx_error=" << b.read(axi_stream_base + 0x0c)
              << " rx_snapshot_error=" << b.read(axi_stream_base + 0x48)
              << " rx_packets=" << b.read(axi_stream_base + 0x78)
              << " rx_high_water=" << b.read(axi_stream_base + 0x68)
              << " rx_fault_tick=" << b.read64(axi_stream_base + 0x6c, axi_stream_base + 0x70)
              << " mode_status=0x" << std::hex << b.read(axi_stream_base + 0xa0) << std::dec
              << " tx_status=" << b.read(tx_bank + 8)
              << " tx_parser=" << b.read(tx_bank + 0x0c)
              << " tx_player=" << b.read(tx_bank + 0x48)
              << " tx_packets=" << b.read(tx_bank + 0x74)
              << " tx_samples=" << b.read64(tx_bank + 0x60, tx_bank + 0x80)
              << " tx_fault_flags=0x" << std::hex << b.read(tx_bank + 0x84)
              << " tx_reader_status=0x" << b.read(tx_bank + 0x98) << std::dec
              << " tx_fault_tick=" << b.read64(tx_bank + 0x88, tx_bank + 0x8c)
              << " tx_fault_target=" << b.read64(tx_bank + 0x90, tx_bank + 0x94) << '\n';
}

void configure_digital(board& b)
{
    b.spi(0x3f4, 0);
    b.spi(0x3f5, 1);
    for (unsigned c = 0; c < 4; ++c) {
        b.write(0x44a00400 + c * 0x40, 0x51);
        b.write(0x44a04414 + c * 0x40, 0);
        b.write(0x44a04418 + c * 0x40, 2);
    }
    b.write(0x44a04044, 1);
}

struct duplex_cleanup {
    board& b;
    sdr::driver::u230_ad9361_controller& radio;
    bool open[2]{};
    bool configured = false;
    bool warm = false;

    void mute()
    {
        if (warm) {
            for (unsigned c = 0; c < 4; ++c)
                b.write(0x44a04418 + c * 0x40, 3);
            b.write(0x44a04044, 1);
        } else {
            radio.mute_rf_tx();
        }
        b.spi(0x3f5, 0);
        b.spi(0x3f4, 0);
    }

    void close()
    {
        if (configured) {
            mute();
            configured = false;
        }
        for (unsigned direction = 0; direction < 2; ++direction) {
            if (open[direction]) {
                b.device.close_ring(direction != 0);
                open[direction] = false;
            }
        }
    }

    ~duplex_cleanup()
    {
        if (configured) {
            try {
                mute();
            } catch (const std::exception& error) { std::cerr << "MUTE_FAILED " << error.what() << '\n'; }
        }
        if (open[1]) {
            try {
                const auto status = b.read(tx_bank + 8);
                if ((status & 0x25u) == 1u && (b.read(tx_bank + 4) & 0x20u)) {
                    b.command(tx_bank, 2);
                    if (!(b.read(tx_bank + 8) & 0x20u))
                        throw protocol_error("U230 DAC ABORT did not acknowledge");
                }
            } catch (const std::exception& error) { std::cerr << "ABORT_FAILED " << error.what() << '\n'; }
        }
        for (unsigned direction = 0; direction < 2; ++direction) {
            if (open[direction]) {
                try { b.device.close_ring(direction != 0); }
                catch (const std::exception& error) { std::cerr << "CLOSE_FAILED " << error.what() << '\n'; }
            }
        }
    }
};

void prepare_tone(std::vector<uint8_t>& tx, unsigned channel)
{
    std::array<uint8_t, 64 * 8> period{};
    for (unsigned i = 0; i < 64; ++i) {
        const double phase = 2 * pi * i / 64;
        encode_sc16(period.data() + i * 8 + channel * 4, true,
                    static_cast<int16_t>(std::lround(2048 * std::cos(phase))),
                    static_cast<int16_t>(std::lround(2048 * std::sin(phase))));
    }
    for (unsigned i = 0; i < tx_packets; ++i) {
        auto* target = tx.data() + size_t(i) * iq_packet_bytes + 16;
        const unsigned phase = (i * packet_ticks) % 64;
        for (unsigned sample = 0; sample < packet_ticks; ++sample)
            std::memcpy(target + sample * 8, period.data() + ((phase + sample) % 64) * 8, 8);
    }
}

void stream(board& b, std::vector<uint8_t>& tx, std::vector<uint8_t>& rx,
            uint64_t rx_tick, uint64_t tx_tick)
{
    unsigned tx_issued = 0, tx_done = 0, rx_issued = 0, rx_done = 0;
    unsigned tx_next = 0, tx_reap = 0, rx_next = 0, rx_reap = 0;
    std::array<unsigned, slots> tx_count{}, rx_count{};

    const auto submit = [&](bool transmit, unsigned count) {
        auto& issued = transmit ? tx_issued : rx_issued;
        auto& next = transmit ? tx_next : rx_next;
        auto& lengths = transmit ? tx_count : rx_count;
        b.device.submit_ring(transmit, next, count * iq_packet_bytes,
                            transmit ? tx.data() + size_t(issued) * iq_packet_bytes : nullptr);
        lengths[next] = count;
        issued += count;
        next = (next + 1) % slots;
    };
    const auto reap = [&](bool transmit) {
        auto& next = transmit ? tx_reap : rx_reap;
        auto& done = transmit ? tx_done : rx_done;
        auto& lengths = transmit ? tx_count : rx_count;
        const auto count = lengths[next];
        if (!count || !b.device.reap_ring(transmit, next, count * iq_packet_bytes,
                                          transmit ? nullptr : rx.data() + size_t(done) * iq_packet_bytes))
            return false;
        lengths[next] = 0;
        done += count;
        next = (next + 1) % slots;
        return true;
    };

    for (unsigned i = 0; i < slots; ++i) submit(false, batch);
    for (unsigned i = 0; i < tx_packets; ++i)
        encode_iq_header(tx.data() + size_t(i) * iq_packet_bytes, true,
                         {iq_packet_bytes, 0, uint16_t(i), tx_tick + uint64_t(i) * packet_ticks});
    b.write(axi_stream_base + 0x28, static_cast<uint32_t>(rx_tick));
    b.write(axi_stream_base + 0x2c, static_cast<uint32_t>(rx_tick >> 32));
    b.command(axi_stream_base, 3);
    b.command(tx_bank, 1);
    std::cout << "ARMED rx_tick=" << rx_tick << " tx_tick=" << tx_tick << '\n';
    // The hardware can hold 32 packets while it waits for the first TX tick.
    // Larger submissions can block peer PCIe reads until playback starts.
    submit(true, tx_preload);

    const auto deadline = clock_type::now() + 4s;
    bool checked_first_rx = false;
    clock_type::time_point rx_gate{}, first_tx{}, submitted_tx{};
    while (tx_done < tx_packets || rx_done < rx_packets) {
        bool progress = reap(false);
        if (rx_done && !checked_first_rx) {
            const auto first = decode_iq_header(rx.data(), iq_packet_bytes, false);
            if (first.timestamp != rx_tick || first.seq != 0 || first.length != iq_packet_bytes)
                throw protocol_error("U230 first RX batch does not match the scheduled capture");
            checked_first_rx = true;
        }
        if (rx_done >= preroll - batch && rx_gate == clock_type::time_point{}) {
            const unsigned index = rx_done - 1;
            const auto last = decode_iq_header(rx.data() + size_t(index) * iq_packet_bytes,
                                               iq_packet_bytes, false);
            if (last.timestamp != rx_tick + uint64_t(index) * packet_ticks ||
                last.seq != uint16_t(index) || last.length != iq_packet_bytes)
                throw protocol_error("U230 RX timestamp did not match the TX continuation gate");
            rx_gate = clock_type::now();
        }
        while (rx_issued < rx_packets && rx_count[rx_next] == 0) {
            submit(false, std::min(batch, rx_packets - rx_issued));
            progress = true;
        }
        if (reap(true)) progress = true;
        if (rx_gate != clock_type::time_point{}) {
            while (tx_issued < tx_packets && tx_count[tx_next] == 0) {
                const bool first = tx_issued == tx_preload;
                if (first) first_tx = clock_type::now();
                submit(true, std::min(batch, tx_packets - tx_issued));
                if (first) submitted_tx = clock_type::now();
                progress = true;
            }
        }
        if (clock_type::now() >= deadline) {
            std::cerr << "DMA_TIMEOUT tx=" << tx_done << '/' << tx_issued
                      << " rx=" << rx_done << '/' << rx_issued << '\n';
            throw protocol_error("U230 timed duplex did not drain");
        }
        if (!progress && rx_done == 0)
            std::this_thread::sleep_for(1ms);
    }
    std::cout << "DMA_DRAIN tx=" << tx_done << " rx=" << rx_done
              << " first_continuation_after_rx_gate_us="
              << std::chrono::duration_cast<std::chrono::microseconds>(first_tx - rx_gate).count()
              << " first_continuation_duration_us="
              << std::chrono::duration_cast<std::chrono::microseconds>(submitted_tx - first_tx).count()
              << '\n';
}

void analyze(const std::vector<uint8_t>& rx, unsigned channel, uint64_t rx_tick)
{
    std::array<std::complex<double>, 64> reference{};
    for (unsigned i = 0; i < 64; ++i)
        reference[i] = std::polar(1.0, -2 * pi * i / 64);
    std::array<std::array<double, 2>, 2> power{};
    std::array<std::complex<double>, 2> sum{};
    std::array<unsigned, 2> windows{};
    unsigned block = 0;
    for (unsigned p = 0; p < rx_packets; ++p) {
        const auto* packet = rx.data() + size_t(p) * iq_packet_bytes;
        const auto header = decode_iq_header(packet, iq_packet_bytes, false);
        if (header.length != iq_packet_bytes || header.seq != uint16_t(p) ||
            header.timestamp != rx_tick + uint64_t(p) * packet_ticks)
            throw protocol_error("U230 RX packet sequence or timestamp discontinuity");
        const bool off = p >= 128 && p < preroll - 128;
        const bool on = p >= preroll + 128 && p < preroll + tx_packets - 128;
        if (!off && !on) {
            block = 0;
            sum = {};
            continue;
        }
        for (unsigned k = 0; k < packet_ticks; ++k) {
            for (unsigned lane = 0; lane < 2; ++lane) {
                int16_t i, q;
                decode_sc16(packet + 16 + k * 8 + lane * 4, false, i, q);
                sum[lane] += std::complex<double>(i, q) * reference[block % 64];
            }
            if (++block == 4096) {
                const unsigned index = on ? 1 : 0;
                ++windows[index];
                for (unsigned lane = 0; lane < 2; ++lane)
                    power[index][lane] += std::norm(sum[lane]) / (4096.0 * 4096.0);
                block = 0;
                sum = {};
            }
        }
    }
    std::array<double, 2> gain{};
    for (unsigned lane = 0; lane < 2; ++lane) {
        const double baseline = power[0][lane] / windows[0];
        const double signal = power[1][lane] / windows[1];
        gain[lane] = 10 * std::log10((signal + 1e-12) / (baseline + 1e-12));
        std::cout << "TONE_960K RX" << lane + 1 << " on_dbfs="
                  << 10 * std::log10((signal + 1e-12) / (2048.0 * 2048.0))
                  << " on_off_db=" << gain[lane] << '\n';
    }
    if (gain[channel] < 10)
        throw protocol_error("U230 selected RX did not detect the +960 kHz tone");
}
} // namespace

int main(int argc, char** argv)
try {
    std::cout << std::unitbuf;
    if (argc == 2 && std::string_view(argv[1]) == "--flush-drained-rx") {
        board b;
        constexpr auto rx = axi_stream_base;
        const auto status = b.read(rx + 8);
        if ((status & 0xffu) != 0x74u || b.read(rx + 0x0c) || b.read(rx + 0x64))
            throw protocol_error("RX FLUSH requires a drained source with no fault or queued packets");
        // Opening an empty generation requires the driver and hardware to
        // have released the previous RX ring. Keep it owned through FLUSH.
        b.device.open_ring(false);
        b.command(rx, 7);
        if ((b.read(rx + 8) & 0xffu) || b.read(rx + 0x0c) || b.read(rx + 0x64))
            throw protocol_error("RX FLUSH did not reach idle");
        b.device.close_ring(false);
        std::cout << "PASS_RX_FLUSH drained source returned to idle\n";
        return 0;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--status") {
        board b;
        std::cout << "STREAM_CAPS rx=0x" << std::hex << b.read(axi_stream_base + 4)
                  << " tx=0x" << b.read(tx_bank + 4) << std::dec << '\n';
        report_stream_status(b);
        return 0;
    }
    constexpr auto usage = "usage: u230_windows_duplex --digital|--rf --tx1|--tx2 [RF capture path]";
    if (argc < 3 || argc > 4)
        throw std::invalid_argument(usage);
    const std::string_view mode(argv[1]), selected(argv[2]);
    const bool warm = mode == "--digital-warm";
    if ((mode != "--digital" && mode != "--rf" && !warm) ||
        (selected != "--tx1" && selected != "--tx2") || (argc == 4 && mode != "--rf"))
        throw std::invalid_argument(usage);
    const unsigned channel = selected == "--tx1" ? 0 : 1;
    std::vector<uint8_t> tx(size_t(tx_packets) * iq_packet_bytes), rx(size_t(rx_packets) * iq_packet_bytes);
    prepare_tone(tx, channel);
    board b;
    std::cout << "STREAM_CAPS rx=0x" << std::hex << b.read(axi_stream_base + 4)
              << " tx=0x" << b.read(tx_bank + 4) << std::dec << '\n';
    sdr::driver::u230_ad9361_controller radio({
        [&](uint16_t a) { return static_cast<uint8_t>(b.access(target_spi, a, opcode_read32)); },
        [&](uint16_t a, uint8_t v) { b.spi(a, v); },
        [&](uint32_t a) { return b.read(a); },
        [&](uint32_t a, uint32_t v) { b.write(a, v); }
    });
    sdr::api::U230Ad9361Options init;
    init.sample_rate_hz = rate;
    init.rx_lo_hz = lo;
    init.tx_lo_hz = lo;
    init.bandwidth_hz = 56000000;
    if (warm) {
        if (!(b.read(axi_stream_base + 8) & 0x800u) || b.read(axi_stream_base + 0x1c) != rate)
            throw protocol_error("warm digital retry requires an initialized 61.44 MS/s board");
        for (unsigned c = 0; c < 4; ++c)
            if (b.read(0x44a04418 + c * 0x40) != 3)
                throw protocol_error("warm digital retry requires muted DAC sources");
    } else {
        const auto initialized = radio.initialize(init);
        if (initialized.sample_rate_hz != rate || initialized.tx_sample_rate_hz != rate)
            throw protocol_error("U230 duplex requires exactly 61.44 MS/s");
        radio.mute_rf_tx();
    }
    duplex_cleanup cleanup{b, radio};
    cleanup.warm = warm;
    if (b.read(axi_stream_base + 8) & 8u)
        throw protocol_error("U230 RX source is in FAULT. Reset FPGA before retrying.");
    b.command(axi_stream_base, 7);
    const auto tx_status = b.read(tx_bank + 8);
    const bool latched_fault = (b.read(axi_stream_base + 0xa0) & 0x80u) != 0;
    if (latched_fault && (b.read(tx_bank + 4) & 0x60u) != 0x60u)
        throw protocol_error("U230 TX format fault is latched. Reset FPGA before retrying.");
    if ((tx_status & 0x21u) == 1u)
        b.command(tx_bank, 2);
    if (latched_fault) {
        if (!(b.read(tx_bank + 8) & 0x20u))
            throw protocol_error("U230 DAC ABORT acknowledgement is required before TX FLUSH");
        // A newly opened ring proves the driver freed the previous DMA generation.
        for (unsigned direction = 0; direction < 2; ++direction) {
            b.device.open_ring(direction != 0);
            cleanup.open[direction] = true;
        }
        cleanup.close();
        std::cout << "RECOVERY DAC_ABORT_ACK DMA_RINGS_CLOSED\n";
    }
    b.command(tx_bank, 7);
    const auto clean_deadline = clock_type::now() + 500ms;
    for (;;) {
        const auto mode_status = b.read(axi_stream_base + 0xa0);
        if (mode_status & 8u)
            break;
        if (mode_status & 0x80u)
            throw protocol_error("U230 TX format fault is latched. Reset FPGA before retrying.");
        if (clock_type::now() >= clean_deadline)
            throw protocol_error("U230 paired mode did not become ready: " + std::to_string(mode_status));
        std::this_thread::sleep_for(1ms);
    }
    b.write(axi_stream_base + 0x10, 3);
    if (b.read(axi_stream_base + 0x10) != 3 || b.read(tx_bank + 0x10) != 3)
        throw protocol_error("U230 paired 2R2T channel mask did not apply");
    b.write(axi_stream_base + 0x18, iq_packet_bytes);
    b.write(axi_stream_base + 0x1c, rate);
    b.write(axi_stream_base + 0x20, rx_packets);
    b.write(tx_bank + 0x20, tx_packets);

    b.device.open_ring(false);
    cleanup.open[0] = true;
    b.device.open_ring(true);
    cleanup.open[1] = true;
    cleanup.configured = true;
    if (mode == "--rf") {
        sdr::api::U230RfStreamOptions rf;
        rf.tx_enable = true;
        rf.rx_gain_db = {20, 20};
        rf.tx_attenuation_mdB = {89750, 89750};
        rf.tx_attenuation_mdB[channel] = 60000;
        const auto applied = radio.configure_rf_stream(rf);
        if (applied.rx_lo_hz != lo || applied.tx_lo_hz != lo ||
            applied.rx_port != rf.rx_port || applied.tx_port != rf.tx_port ||
            applied.rx_gain_db != rf.rx_gain_db || applied.tx_attenuation_mdB != rf.tx_attenuation_mdB ||
            b.access(target_spi, 0x3f4, opcode_read32) != 0 ||
            b.access(target_spi, 0x3f5, opcode_read32) != 0)
            throw protocol_error("U230 RF readback does not match the shielded bench configuration");
        std::cout << "RF_CONFIG tx=" << channel + 1 << " rx_lo=" << applied.rx_lo_hz
                  << " tx_lo=" << applied.tx_lo_hz << " attenuation_mdb="
                  << applied.tx_attenuation_mdB[0] << ',' << applied.tx_attenuation_mdB[1] << '\n';
    } else {
        configure_digital(b);
    }
    b.command(axi_stream_base, 6);
    const auto now = b.read64(axi_stream_base + 0x50, axi_stream_base + 0x54);
    const uint64_t rx_tick = now + rate;
    const uint64_t tx_tick = rx_tick + uint64_t(preroll) * packet_ticks;
    stream(b, tx, rx, rx_tick, tx_tick);
    report_stream_status(b);
    if (b.read(axi_stream_base + 0x0c) || b.read(axi_stream_base + 0x48) ||
        b.read(axi_stream_base + 0x78) != rx_packets ||
        b.read(tx_bank + 0x0c) || b.read(tx_bank + 0x48) || (b.read(tx_bank + 8) & 0x1c) != 4 ||
        b.read(tx_bank + 0x74) != tx_packets ||
        b.read64(tx_bank + 0x60, tx_bank + 0x80) != uint64_t(tx_packets) * packet_ticks ||
        b.read64(tx_bank + 0x64, tx_bank + 0x68) != tx_tick ||
        b.read64(tx_bank + 0x6c, tx_bank + 0x70) != tx_tick + uint64_t(tx_packets) * packet_ticks - 1)
        throw protocol_error("U230 TX player or RX source reported incomplete duplex");
    cleanup.close();
    b.command(axi_stream_base, 7);
    b.command(tx_bank, 7);
    std::cout << "STREAM_TIMING tx_first_tick=" << tx_tick
              << " tx_last_tick=" << tx_tick + uint64_t(tx_packets) * packet_ticks - 1 << '\n';
    if (argc == 4) {
        std::ofstream capture(argv[3], std::ios::binary);
        capture.write(reinterpret_cast<const char*>(rx.data()), static_cast<std::streamsize>(rx.size()));
        capture.close();
        if (!capture)
            throw std::runtime_error("U230 RF capture write failed");
        std::cout << "RX_CAPTURE bytes=" << rx.size() << " path=" << argv[3] << '\n';
    }
    analyze(rx, channel, rx_tick);
    std::cout << "PASS_DUPLEX rate=" << rate << " mask=3 rx_packets=" << rx_packets
              << " tx_packets=" << tx_packets << " tx_channel=" << channel + 1 << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << "FAIL_DUPLEX " << error.what() << '\n';
    return 1;
}
