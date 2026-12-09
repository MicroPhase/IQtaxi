#include "U230/u230_iq_protocol.hpp"
#include "U230/u230_windows_control.hpp"
#include "U230/u230_ad9361_controller.hpp"

#include <charconv>
#include <chrono>
#include <functional>
#include <iostream>
#include <limits>
#include <string_view>
#include <thread>

namespace {

struct loopback_restore {
    std::function<void()> restore;

    ~loopback_restore()
    {
        if (restore) {
            try { restore(); }
            catch (const std::exception& error) { std::cerr << "RESTORE_FAILED " << error.what() << '\n'; }
        }
    }
};

constexpr unsigned packet_samples = 1020;
constexpr unsigned tx_bank = 0x100;

uint16_t sample_code(unsigned index)
{
    return static_cast<uint16_t>(index % 2047 + 1);
}

} // namespace

int main(int argc, char** argv)
try {
    using namespace sdr::driver::u230;
    using clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    uint32_t rate = 0;
    if (argc < 3 || std::string_view(argv[1]) != "--run")
        throw std::invalid_argument("usage: u230_windows_rx_smoke --run <sample-rate-hz> [--init] [--loopback]");
    bool initialize = false;
    bool loopback = false;
    for (int i = 3; i < argc; ++i) {
        const std::string_view flag(argv[i]);
        if (flag == "--init" && !initialize) initialize = true;
        else if (flag == "--loopback" && !loopback) loopback = true;
        else throw std::invalid_argument("unexpected option: " + std::string(flag));
    }
    const std::string_view argument(argv[2]);
    const auto end = argument.data() + argument.size();
    const auto parsed = std::from_chars(argument.data(), end, rate);
    if (parsed.ec != std::errc{} || parsed.ptr != end || rate == 0 || rate > 61440000)
        throw std::invalid_argument("sample rate must be 1..61440000 Hz");

    windows_control device(0);
    uint32_t sequence = 1;
    const auto access = [&](uint8_t target, uint32_t address, uint16_t opcode, uint32_t value = 0) {
        request command{};
        command.target = target;
        command.opcode = opcode;
        command.seq = sequence++;
        command.address = address;
        command.args[0] = value;
        const auto reply = device.transact(command, 1000);
        if (reply.status != status_ok)
            throw protocol_error("U230 register operation failed at address " + std::to_string(address) +
                                 ", status " + std::to_string(reply.status));
        if (reply.values[1] || reply.values[2] || reply.values[3] ||
            (opcode == opcode_write32 && reply.values[0] != value) ||
            (target == target_spi && reply.values[0] > 255))
            throw protocol_error("U230 register response does not match the request");
        return reply.values[0];
    };
    const auto read = [&](uint32_t offset) {
        return access(target_axi, axi_stream_base + offset, opcode_read32);
    };
    const auto write = [&](uint32_t offset, uint32_t value) {
        access(target_axi, axi_stream_base + offset, opcode_write32, value);
    };
    const auto command = [&](uint32_t opcode, unsigned bank = 0u) {
        const uint32_t expected = read(bank + 0x40) + 1;
        write(bank + 0x3c, opcode);
        const auto deadline = clock::now() + 300ms;
        while (read(bank + 0x44) != expected) {
            if (clock::now() >= deadline)
                throw protocol_error("U230 stream command completion timeout");
            std::this_thread::sleep_for(1ms);
        }
        if (bank == 0 && read(0x48) != 0)
            throw protocol_error("U230 rejected RX command " + std::to_string(opcode));
    };

    constexpr unsigned packets = 4;
    constexpr uint8_t channel_mask = 1;
    if (read(0) != 2 || (read(4) & 0x603) != 0x603)
        throw protocol_error("U230 RX stream ABI v2 is required");
    const uint32_t status = read(8);
    const auto state = (status >> 4) & 15;
    constexpr uint32_t tx_busy_or_faulted = 0x1b;
    if ((state != 0 && state != 7) || (read(0x108) & tx_busy_or_faulted) != 0)
        throw protocol_error("U230 finite RX requires an idle RX source and inactive TX");
    if (read(0x74) < packets)
        throw protocol_error("U230 source queue cannot hold this finite capture");

    sdr::driver::u230_ad9361_controller radio({
        [&](uint16_t address) { return static_cast<uint8_t>(access(target_spi, address, opcode_read32)); },
        [&](uint16_t address, uint8_t value) { access(target_spi, address, opcode_write32, value); },
        [&](uint32_t address) { return access(target_axi, address, opcode_read32); },
        [&](uint32_t address, uint32_t value) { access(target_axi, address, opcode_write32, value); }
    });
    if (initialize) {
        sdr::api::U230Ad9361Options options;
        options.sample_rate_hz = rate;
        const auto report = radio.initialize(options);
        radio.mute_rf_tx();
        rate = report.sample_rate_hz;
        std::cout << "PASS AD9361 init and PN sample_rate=" << rate << std::endl;
    }
    if ((read(8) & 0x800) == 0)
        throw protocol_error("U230 radio is not ready. Initialize AD9361 before capture.");

    loopback_restore restore;
    uint64_t rx_start = 0;
    uint64_t tx_start = 0;
    if (loopback) {
        if ((read(4) & 0x2000) == 0 || read(tx_bank) != 2 || (read(tx_bank + 4) & 7) != 7)
            throw protocol_error("U230 requires timed RX and TX ABI v2 for loopback");
        const auto bist = access(target_spi, 0x3f4, opcode_read32);
        const auto loop = access(target_spi, 0x3f5, opcode_read32);
        std::array<uint32_t, 4> adc{}, source{}, correction{};
        for (unsigned c = 0; c < adc.size(); ++c) {
            adc[c] = access(target_axi, 0x44a00400 + c * 0x40, opcode_read32);
            correction[c] = access(target_axi, 0x44a04414 + c * 0x40, opcode_read32);
            source[c] = access(target_axi, 0x44a04418 + c * 0x40, opcode_read32);
            if (source[c] != 3)
                throw protocol_error("U230 loopback needs the DAC zero source. Run with --init.");
        }
        restore.restore = [&, bist, loop, adc, source, correction] {
            for (unsigned c = 0; c < adc.size(); ++c) {
                access(target_axi, 0x44a04418 + c * 0x40, opcode_write32, source[c]);
                access(target_axi, 0x44a04414 + c * 0x40, opcode_write32, correction[c]);
                access(target_axi, 0x44a00400 + c * 0x40, opcode_write32, adc[c]);
            }
            access(target_axi, 0x44a04044, opcode_write32, 1);
            access(target_spi, 0x3f5, opcode_write32, loop);
            access(target_spi, 0x3f4, opcode_write32, bist);
        };
        access(target_spi, 0x3f4, opcode_write32, 0);
        access(target_spi, 0x3f5, opcode_write32, (loop & ~0x80u) | 1u);
        for (unsigned c = 0; c < adc.size(); ++c) {
            access(target_axi, 0x44a00400 + c * 0x40, opcode_write32, 0x51);
            access(target_axi, 0x44a04414 + c * 0x40, opcode_write32, 0);
            access(target_axi, 0x44a04418 + c * 0x40, opcode_write32, 2);
        }
        access(target_axi, 0x44a04044, opcode_write32, 1);
        command(7, tx_bank);
        write(tx_bank + 0x20, 1);
    }

    command(7);
    write(0x10, channel_mask);
    write(0x18, 4096);
    write(0x1c, rate);
    write(0x20, packets);
    if (loopback) {
        command(6);
        const auto now_low = read(0x50);
        const uint64_t now = now_low | (uint64_t(read(0x54)) << 32);
        if (now > std::numeric_limits<uint64_t>::max() - rate - packets * packet_samples)
            throw protocol_error("U230 loopback would wrap the sample counter");
        rx_start = now + rate;
        tx_start = rx_start + packet_samples;
        write(0x28, static_cast<uint32_t>(rx_start));
        write(0x2c, static_cast<uint32_t>(rx_start >> 32));
        command(3);
        command(1, tx_bank);
        std::array<uint8_t, 4096> packet{};
        encode_iq_header(packet.data(), true, {4096, 0, 0, tx_start});
        for (unsigned sample = 0; sample < packet_samples; ++sample) {
            const auto value = sample_code(sample);
            encode_sc16(packet.data() + 16 + sample * 4, true,
                        static_cast<int16_t>(value << 4),
                        static_cast<int16_t>((4095u - value) << 4));
        }
        device.send_iq_packet(packet, 1000);
    } else {
        command(1);
    }

    uint64_t first_tick = 0;
    uint64_t samples = 0;
    uint64_t first_echo = 0;
    unsigned echoed = 0;
    for (unsigned index = 0; index < packets; ++index) {
        const auto packet = device.receive_iq_packet(loopback ? 2000 : 1000);
        const auto header = decode_iq_header(packet.data(), packet.size(), false);
        if (index == 0)
            first_tick = header.timestamp;
        if (header.length != packet.size() || header.seq != index ||
            samples > std::numeric_limits<uint64_t>::max() - first_tick ||
            header.timestamp != first_tick + samples)
            throw protocol_error("U230 RX packet length, sequence or timestamp mismatch");
        if (loopback) {
            for (unsigned sample = 0; sample < packet_samples; ++sample) {
                int16_t i, q;
                decode_sc16(packet.data() + 16 + sample * 4, false, i, q);
                const uint64_t tick = header.timestamp + sample;
                if ((i | q) == 0) {
                    if (echoed != 0 && echoed != packet_samples)
                        throw protocol_error("zero gap in U230 loopback payload");
                    continue;
                }
                if (echoed == 0) first_echo = tick;
                const auto value = sample_code(echoed);
                if (echoed == packet_samples || tick != first_echo + echoed ||
                    (static_cast<uint16_t>(i) & 4095u) != value ||
                    (static_cast<uint16_t>(q) & 4095u) != 4095u - value)
                    throw protocol_error("U230 loopback IQ mismatch at sample " + std::to_string(echoed));
                ++echoed;
            }
        }
        samples += samples_per_channel(header.length, channel_mask);
    }

    const auto drain_deadline = clock::now() + 100ms;
    while (((read(8) >> 4) & 15) != 7) {
        if (read(0x0c) != 0 || clock::now() >= drain_deadline)
            throw protocol_error("U230 RX did not drain after the finite capture");
        std::this_thread::sleep_for(1ms);
    }
    command(6);
    if (read(0x0c) != 0 || read(0x78) != packets)
        throw protocol_error("U230 RX final state or committed packet count mismatch");
    command(7);
    if (loopback) {
        command(6, tx_bank);
        const auto read_tx64 = [&](unsigned low, unsigned high) {
            const auto low_value = read(tx_bank + low);
            return low_value | (uint64_t(read(tx_bank + high)) << 32);
        };
        if ((read(tx_bank + 8) & 0x1c) != 4 || read(tx_bank + 0x0c) != 0 ||
            read(tx_bank + 0x48) != 0 || read(tx_bank + 0x74) != 1 ||
            read_tx64(0x60, 0x80) != packet_samples || read_tx64(0x64, 0x68) != tx_start ||
            read_tx64(0x6c, 0x70) != tx_start + packet_samples - 1 ||
            first_tick != rx_start || echoed != packet_samples ||
            first_echo < tx_start || first_echo - tx_start >= packet_samples)
            throw protocol_error("U230 timed loopback packet, player or timestamp mismatch");
        command(7, tx_bank);
        restore.restore();
        restore.restore = {};
        std::cout << "PASS Windows U230 TX/RX digital loopback samples=" << echoed
                  << " tx_tick=" << tx_start << " rx_echo_tick=" << first_echo
                  << " latency_ticks=" << first_echo - tx_start << '\n';
    }
    std::cout << "PASS Windows U230 finite RX packets=" << packets << " samples=" << samples
              << " first_tick=" << first_tick << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
