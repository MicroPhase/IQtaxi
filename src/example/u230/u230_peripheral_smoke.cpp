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
    const auto value = std::stoull(text, &used, 0);
    if (used != text.size() || value > std::numeric_limits<uint32_t>::max())
        throw std::invalid_argument(std::string("invalid ") + name + ": " + text);
    return static_cast<uint32_t>(value);
}

bool board_ready(uint32_t status)
{
    constexpr uint32_t ready = 0x0f;
    constexpr uint32_t faults = (1u << 4) | (1u << 5);
    return (status & ready) == ready && (status & faults) == 0;
}

void run_scratch_test(sdr::api::U230ControlDevice& device)
{
    constexpr uint32_t scratch = 0x44a10008;
    constexpr uint32_t patterns[] = {0xa55a1234, 0x5aa5edcb};
    const uint32_t original = device.readAxi32(scratch);
    try {
        for (uint32_t pattern : patterns) {
            device.writeAxi32(scratch, pattern);
            if (device.readAxi32(scratch) != pattern)
                throw std::runtime_error("RF scratch readback mismatch");
        }
    } catch (...) {
        const auto operation_error = std::current_exception();
        try {
            device.writeAxi32(scratch, original);
            if (device.readAxi32(scratch) != original)
                throw std::runtime_error("scratch restore readback mismatch");
        } catch (const std::exception& restore_error) {
            throw std::runtime_error(std::string("scratch test failed and restore failed: ") + restore_error.what());
        }
        std::rethrow_exception(operation_error);
    }
    device.writeAxi32(scratch, original);
    if (device.readAxi32(scratch) != original)
        throw std::runtime_error("scratch original value was not restored");
    std::cout << "scratch_test=PASS restored=0x" << std::hex << std::setw(8)
              << std::setfill('0') << original << std::dec << '\n';
}

void usage(const char* program)
{
    std::cout << "Usage: " << program << " [--id N] [--release-reset] [--self-test]\n"
              << "Default action reads board status and, when ready, SPI product ID at 0x37.\n"
              << "--release-reset releases the board reset request. --self-test writes and restores RF scratch.\n";
}
}

int main(int argc, char** argv)
{
    try {
        int id = 0;
        bool release_reset = false;
        bool self_test = false;
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--help") { usage(argv[0]); return 0; }
            if (arg == "--id" && i + 1 < argc) {
                const auto parsed = parse_u32(argv[++i], "FPGA id");
                if (parsed > static_cast<uint32_t>(std::numeric_limits<int>::max()))
                    throw std::invalid_argument("FPGA id is too large");
                id = static_cast<int>(parsed);
            } else if (arg == "--release-reset") {
                release_reset = true;
            } else if (arg == "--self-test") {
                self_test = true;
            } else {
                throw std::invalid_argument("unknown or incomplete argument: " + arg);
            }
        }

        {
            sdr::api::U230ControlDevice device(id);
            const auto& info = device.info();
            std::cout << "device=U230 id=" << id << " build_id=0x" << std::hex << std::setw(8)
                      << std::setfill('0') << info.build_id << " capabilities=0x" << std::setw(8)
                      << info.capabilities << std::dec << '\n';

            if (release_reset) {
                constexpr uint32_t gpio_out = 0x44a10040;
                constexpr uint32_t gpio_oe = 0x44a10048;
                const uint32_t output = device.readAxi32(gpio_out);
                const uint32_t enable = device.readAxi32(gpio_oe);
                device.writeAxi32(gpio_out, output | 1u);
                device.writeAxi32(gpio_oe, enable | 1u);
                std::cout << "reset_release=requested\n";
            }

            const uint32_t status = device.readAxi32(0x44a10004);
            std::cout << "board_status=0x" << std::hex << std::setw(8) << std::setfill('0')
                      << status << std::dec << '\n';
            if (!board_ready(status)) {
                std::cout << "board=notready" << (self_test ? " self_test=skipped" : "") << '\n';
            } else {
                std::cout << "board=ready\n";
                if (self_test) run_scratch_test(device);
                else {
                    const uint8_t product = device.readSpi8(0x37);
                    std::cout << "spi_product_id[0x37]=0x" << std::hex << std::setw(2)
                              << std::setfill('0') << unsigned(product) << std::dec << '\n';
                }
            }
        }
        std::cout << "close_state=closed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL_U230_PERIPHERAL_SMOKE " << error.what() << '\n';
        return 1;
    }
}
