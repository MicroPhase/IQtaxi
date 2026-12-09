#include "U230/u230_windows_control.hpp"

#include <charconv>
#include <iostream>
#include <random>
#include <string_view>

int main(int argc, char** argv)
try {
    using namespace sdr::driver::u230;
    unsigned index = 0;
    if (argc > 2) throw std::invalid_argument("usage: u230_windows_get_info [device-index]");
    if (argc == 2) {
        const std::string_view argument(argv[1]);
        const auto end = argument.data() + argument.size();
        const auto parsed = std::from_chars(argument.data(), end, index);
        if (parsed.ec != std::errc{} || parsed.ptr != end)
            throw std::invalid_argument("device index must be an unsigned decimal integer");
    }

    windows_control device(index);
    request command{};
    command.opcode = opcode_get_info;
    command.seq = 1;
    std::random_device random;
    command.args[0] = random();
    const auto reply = device.transact(command, 1000);
    if (reply.status != status_ok || reply.values[0] != product_u230 ||
        reply.values[3] != command.args[0] ||
        (reply.values[2] & (capability_control | capability_local)) !=
            (capability_control | capability_local))
        throw protocol_error("GET_INFO returned an invalid U230 identity, capabilities or nonce");

    std::cout << "U230 GET_INFO build=0x" << std::hex << reply.values[1]
              << " capabilities=0x" << reply.values[2] << '\n';
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
