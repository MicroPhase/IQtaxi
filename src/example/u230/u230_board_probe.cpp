#include "sdr/api/U230ControlDevice.hpp"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
constexpr uint32_t board_base = 0x44a20400;
constexpr uint32_t flash_status = board_base + 0x20;
constexpr uint32_t flash_result = board_base + 0x24;
constexpr uint32_t flash_read = board_base + 0x28;
constexpr uint32_t flash_read_sfdp = board_base + 0x2c;
constexpr uint32_t flash_read_4byte = board_base + 0x30;
constexpr uint32_t micron_id = 0x20ba19;
constexpr uint32_t macronix_id = 0xc22019;
constexpr uint32_t read_limit = 1u << 24;
constexpr uint32_t read4_limit = 1u << 25;

uint32_t parse_limit(const char* text, uint32_t limit)
{
    const std::string input(text);
    size_t parsed = 0;
    const auto value = std::stoull(input, &parsed, 0);
    if (parsed != input.size() || value > limit)
        throw std::invalid_argument("invalid Flash offset or length");
    return static_cast<uint32_t>(value);
}

uint32_t flash_query(sdr::api::U230ControlDevice& device, uint32_t command, uint32_t value)
{
    device.writeAxi32(command, value);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    do {
        if ((device.readAxi32(flash_status) & 3) == 2) return device.readAxi32(flash_result);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("U230 Flash read timed out");
}

std::vector<uint8_t> flash_read_bytes(sdr::api::U230ControlDevice& device, uint32_t abi,
                                      sdr::api::U230FlashRead operation,
                                      uint32_t address, uint32_t length)
{
    using Read = sdr::api::U230FlashRead;
    if (abi >= 3) return device.readFlash(operation, address, length);
    if (operation == Read::Jedec) {
        const auto word = flash_query(device, flash_status, 1);
        return {uint8_t(word >> 16), uint8_t(word >> 8), uint8_t(word)};
    }
    uint32_t command = flash_read;
    if (operation == Read::Address32) command = flash_read_4byte;
    if (operation == Read::Sfdp) command = flash_read_sfdp;
    std::vector<uint8_t> bytes(length);
    for (uint32_t offset = 0; offset < length; offset += 4) {
        const auto word = flash_query(device, command, address + offset);
        for (uint32_t lane = 0; lane < 4 && offset + lane < length; ++lane)
            bytes[offset + lane] = uint8_t(word >> (24 - 8 * lane));
    }
    return bytes;
}

void probe_flash(sdr::api::U230ControlDevice& device, uint32_t abi)
{
    const auto bytes = flash_read_bytes(device, abi, sdr::api::U230FlashRead::Jedec, 0, 3);
    const auto id = (uint32_t(bytes[0]) << 16) | (uint32_t(bytes[1]) << 8) | bytes[2];
    std::cout << "JEDEC=0x" << std::hex << std::setfill('0') << std::setw(6) << id
              << std::dec << '\n';
    if (id != micron_id && id != macronix_id)
        throw std::runtime_error("JEDEC ID is unknown for U230 board diagnostics");
}

void verify_flash(sdr::api::U230ControlDevice& device, uint32_t abi, std::istream& image, uint32_t size, uint32_t base)
{
    using Read = sdr::api::U230FlashRead;
    const auto mode = abi >= 3 ? Read::Address32 : Read::Address24;
    for (uint32_t offset = 0; offset < size; offset += 4096) {
        const auto address = base + offset;
        const auto bytes = flash_read_bytes(device, abi, mode, address, std::min(4096u, size - offset));
        for (size_t lane = 0; lane < bytes.size(); ++lane) {
            const auto expected = image.get();
            if (expected == std::char_traits<char>::eof())
                throw std::runtime_error("could not read the expected image byte");
            if (uint32_t(expected) != bytes[lane]) {
                std::cerr << "Flash mismatch at 0x" << std::hex << address + lane
                          << ": expected 0x" << expected << ", read 0x" << unsigned(bytes[lane])
                          << std::dec << '\n';
                throw std::runtime_error("Flash image differs");
            }
        }
    }
    std::cout << "Flash verified " << size << " bytes at offset 0x" << std::hex << base << std::dec << '\n';
}

void read_flash(sdr::api::U230ControlDevice& device, uint32_t abi, const std::string& path,
                sdr::api::U230FlashRead operation, uint32_t address, uint32_t length)
{
    std::ofstream output(path, std::ios::binary);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    for (uint32_t offset = 0; offset < length; offset += 4096) {
        const auto bytes = flash_read_bytes(device, abi, operation, address + offset,
                                            std::min(4096u, length - offset));
        output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    output.close();
    std::cout << "Read " << length << " Flash bytes at offset 0x" << std::hex << address << std::dec << '\n';
}

void capture_gps(sdr::api::U230ControlDevice& device, const std::string& path)
{
    (void)device.readGpsUart(512, true);
    std::ofstream output(path, std::ios::binary);
    output.exceptions(std::ios::badbit | std::ios::failbit);
    unsigned bytes = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    do {
        const auto sample = device.readGpsUart();
        if (sample.overflow || sample.framing_error)
            throw std::runtime_error("U230 GPS UART overrun or framing error");
        if (sample.bytes.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        } else {
            output.write(reinterpret_cast<const char*>(sample.bytes.data()), sample.bytes.size());
            bytes += sample.bytes.size();
        }
    } while (std::chrono::steady_clock::now() < deadline);
    output.close();
    const auto gpio = device.readGpsUart(0);
    std::cout << "GPS UART bytes=" << bytes << " overflow=" << gpio.overflow
              << " framing_error=" << gpio.framing_error << '\n';
    if (gpio.pins) std::cout << "GPS pins RESET_N=" << bool(*gpio.pins & 2)
                             << " TXD=" << bool(*gpio.pins & 1) << '\n';
    if (!bytes || gpio.overflow || gpio.framing_error)
        throw std::runtime_error("U230 GPS UART capture incomplete");
}

void program_bin(sdr::api::U230ControlDevice& device, const char* path, uint32_t address)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const auto length = input.tellg();
    if (!input || length <= 0 || length > read4_limit)
        throw std::invalid_argument("expected a readable configuration BIN of up to 32 MiB");
    std::vector<uint8_t> image(static_cast<size_t>(length));
    input.seekg(0);
    input.read(reinterpret_cast<char*>(image.data()), image.size());
    if (!input) throw std::runtime_error("could not read the configuration BIN");
    const auto region = device.getFlashWriteRegion();
    const auto span = (image.size() + 4095) & ~size_t(4095);
    if ((address & 4095) || address < region.start || uint64_t(address) + span > region.limit)
        throw std::invalid_argument("Flash erase interval is outside the firmware write region");
    std::cout << "Erase/program [0x" << std::hex << address << ", 0x" << (address + span)
              << ")" << std::dec << " on U230. Type PROGRAM to proceed: " << std::flush;
    std::string confirmation;
    if (!std::getline(std::cin, confirmation) || confirmation != "PROGRAM")
        throw std::runtime_error("Flash program cancelled");
    device.programFlash(address, image);
    std::cout << "Flash verified " << image.size() << " BIN bytes and sector padding at offset 0x"
              << std::hex << address << std::dec << '\n';
}
} // namespace

int main(int argc, char** argv)
{
    try {
        const auto operation = argc > 1 ? std::string(argv[1]) : "--flash-id";
        if (operation == "--help" && argc == 2) {
            std::cout << "Usage: u230_board_probe [--flash-id | --read-boot-header FILE | "
                         "--read-boot-header-4byte FILE | --sfdp FILE | --verify-only BOOT.bin [ADDRESS] | --gps-out FILE | "
                         "--read-range FILE ADDRESS LENGTH | --flash-write-region | --program-bin FILE ADDRESS]\n";
            return 0;
        }
        const bool gps = operation == "--gps-out" && argc == 3;
        const bool verify = operation == "--verify-only" && (argc == 3 || argc == 4);
        const bool header = operation == "--read-boot-header" && argc == 3;
        const bool header4 = operation == "--read-boot-header-4byte" && argc == 3;
        const bool sfdp = operation == "--sfdp" && argc == 3;
        const bool range = operation == "--read-range" && argc == 5;
        const bool write_region = operation == "--flash-write-region" && argc == 2;
        const bool program = operation == "--program-bin" && argc == 4;
        if (!program && !write_region && !gps && !verify && !header && !header4 && !sfdp && !range && (operation != "--flash-id" || argc > 2))
            throw std::invalid_argument("use --help for valid options");
        const auto address = (range || program || (verify && argc == 4)) ? parse_limit(argv[3], read4_limit) : 0u;
        const auto read_length = range ? parse_limit(argv[4], read4_limit) : 0u;
        if (range && (!read_length || read_length > read4_limit - address))
            throw std::invalid_argument("Flash range must be within 32 MiB");
        std::ifstream image;
        uint32_t size = 0;
        if (verify) {
            image.open(argv[2], std::ios::binary | std::ios::ate);
            const auto length = image.tellg();
            if (!image || length <= 0 || length > read4_limit - address)
                throw std::invalid_argument("expected a readable configuration BIN within Flash bounds");
            size = static_cast<uint32_t>(length);
            image.seekg(0);
        }
        sdr::api::U230ControlDevice device(0);
        std::cout << "U230 build_id=0x" << std::hex << device.info().build_id << std::dec << '\n';
        const auto abi = device.readAxi32(board_base);
        if (abi < 1 || abi > 4)
            throw std::runtime_error("unsupported U230 board services ABI");
        if (abi < 2 && (header4 || sfdp))
            throw std::runtime_error("U230 board services ABI 2 or later required for this operation");
        if (verify && abi < 3 && (address >= read_limit || size > read_limit - address))
            throw std::invalid_argument("legacy Flash verification is limited to the first 16 MiB");
        if (range && abi < 3)
            throw std::runtime_error("U230 board services ABI 3 required for --read-range");
        if (gps) capture_gps(device, argv[2]);
        else if (write_region) {
            const auto region = device.getFlashWriteRegion();
            std::cout << "Flash write region [0x" << std::hex << region.start << ", 0x"
                      << region.limit << ")" << std::dec << '\n';
        } else if (program) program_bin(device, argv[2], address);
        else {
            using Read = sdr::api::U230FlashRead;
            probe_flash(device, abi);
            if (verify) verify_flash(device, abi, image, size, address);
            if (header) read_flash(device, abi, argv[2], Read::Address24, 0, 4096);
            if (header4) read_flash(device, abi, argv[2], Read::Address32, 0, 4096);
            if (sfdp) read_flash(device, abi, argv[2], Read::Sfdp, 0, 512);
            if (range) read_flash(device, abi, argv[2], Read::Address32, address, read_length);
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "u230_board_probe: " << e.what() << '\n';
        return 1;
    }
}
