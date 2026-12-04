#include "sdr/api/U230ControlDevice.hpp"

#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {

uint32_t parse_u32(const std::string& text, const char* name)
{
    std::size_t used = 0;
    const unsigned long long value = std::stoull(text, &used, 0);
    if (used != text.size() || value > std::numeric_limits<uint32_t>::max()) {
        throw std::invalid_argument(std::string("invalid ") + name + ": " + text);
    }
    return static_cast<uint32_t>(value);
}

void print_usage(const char* argv0)
{
    std::cout << "Usage: " << argv0 << " [--id N] [--peek ADDRESS | --poke ADDRESS VALUE | --self-test | --recover-rx]\n"
              << "  --peek only reads the documented U230 LOCAL register map.\n"
              << "  --poke is limited to the RW scratch register at byte address 0x10.\n"
              << "  --self-test preserves, tests, and restores the scratch register.\n"
              << "  --recover-rx clears an RX FAULT after DMA settlement; does not start RX.\n";
}

void run_self_test(sdr::api::U230ControlDevice& device)
{
    constexpr uint32_t scratch = 0x10;
    constexpr uint32_t patterns[] = {0xa55a1234u, 0x5aa5edcbu};
    const uint32_t original = device.peek(scratch);
    try {
        for (uint32_t pattern : patterns) {
            device.poke(scratch, pattern);
            const uint32_t actual = device.peek(scratch);
            if (actual != pattern) {
                throw std::runtime_error("scratch readback mismatch: wrote " +
                    std::to_string(pattern) + ", read " + std::to_string(actual));
            }
        }
    } catch (...) {
        const std::exception_ptr operation_error = std::current_exception();
        try {
            device.poke(scratch, original);
        } catch (const std::exception& restore_error) {
            throw std::runtime_error(std::string("U230 self-test failed and scratch restore failed: ") +
                                     restore_error.what());
        }
        std::rethrow_exception(operation_error);
    }
    device.poke(scratch, original);
    if (device.peek(scratch) != original) {
        throw std::runtime_error("U230 scratch original value was not restored");
    }
    std::cout << "PASS_U230_CONTROL_SELF_TEST scratch_restored=0x"
              << std::hex << std::setw(8) << std::setfill('0') << original << std::dec << '\n';
}

} // namespace

int main(int argc, char** argv)
{
    try {
        int fpga_id = 0;
        enum class action { self_test, peek, poke, recover_rx } selected = action::self_test;
        uint32_t address = 0;
        uint32_t value = 0;
        bool action_seen = false;

        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--help") {
                print_usage(argv[0]);
                return 0;
            }
            if (arg == "--id" && i + 1 < argc) {
                fpga_id = static_cast<int>(parse_u32(argv[++i], "FPGA id"));
                continue;
            }
            if (arg == "--peek" && i + 1 < argc && !action_seen) {
                selected = action::peek;
                address = parse_u32(argv[++i], "address");
                action_seen = true;
                continue;
            }
            if (arg == "--poke" && i + 2 < argc && !action_seen) {
                selected = action::poke;
                address = parse_u32(argv[++i], "address");
                value = parse_u32(argv[++i], "value");
                action_seen = true;
                continue;
            }
            if (arg == "--self-test" && !action_seen) {
                selected = action::self_test;
                action_seen = true;
                continue;
            }
            if (arg == "--recover-rx" && !action_seen) {
                selected = action::recover_rx;
                action_seen = true;
                continue;
            }
            throw std::invalid_argument("unknown or incomplete argument: " + arg);
        }

        sdr::api::U230ControlDevice device(fpga_id);
        const auto& info = device.info();
        std::cout << "device=U230 id=" << fpga_id
                  << " build_id=0x" << std::hex << std::setw(8) << std::setfill('0') << info.build_id
                  << " capabilities=0x" << std::setw(8) << info.capabilities << std::dec << '\n';

        if (selected == action::peek) {
            const uint32_t result = device.peek(address);
            std::cout << "peek[0x" << std::hex << address << "]=0x"
                      << std::setw(8) << std::setfill('0') << result << std::dec << '\n';
        } else if (selected == action::poke) {
            device.poke(address, value);
            const uint32_t result = device.peek(address);
            if (result != value) throw std::runtime_error("poke readback mismatch");
            std::cout << "poke[0x" << std::hex << address << "]=0x"
                      << std::setw(8) << std::setfill('0') << result << std::dec << '\n';
        } else if (selected == action::recover_rx) {
            const auto report = device.recoverRx();
            std::cout << "RX recovered: status_before=0x" << std::hex << report.status_before << std::dec
                      << " error_code=" << report.error_code << " first_error_tick=" << report.first_error_tick
                      << " pending_packets_before=" << report.pending_packets << '\n';
        } else {
            run_self_test(device);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL_U230_CONTROL " << error.what() << '\n';
        return 1;
    }
}
