#include "sdr/api/Device.hpp"
#include "src/driver/U230/u230_control_protocol.hpp"
#if IQTAXI_TEST_U230_ENABLED
#include <v3pcie.h>
#include "src/driver/U230/u230_discovery.hpp"
#include "src/driver/U230/u230_device_impl.hpp"
#endif

#include <array>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <limits>
#include <system_error>
#include <vector>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace {
void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}
#if IQTAXI_TEST_U230_ENABLED
namespace protocol = sdr::driver::u230;
struct Boundary {
    unsigned opens = 0, closes = 0, requests = 0;
    int selected_id = -1;
    std::array<uint8_t, 32> request{};
    int open_errno = 0, h2c_errno = 0, c2h_errno = 0;
    int sent = 8, received = 8;
    uint32_t product = protocol::product_u230, caps = 0xf;
    uint8_t version = protocol::protocol_version;
    uint16_t status = 0;
    bool bad_nonce = false, bad_seq = false;
    void reset() { *this = Boundary{}; }
} boundary;
#endif
}

#if IQTAXI_TEST_U230_ENABLED
// Interpose only the external library boundary. Factory, protocol validation,
// U230ControlDevice and OS exclusive lease are the production implementations.
struct fpga_t { int id; };
extern "C" fpga_t* fpga_open(int id)
{
    ++boundary.opens;
    boundary.selected_id = id;
    if (boundary.open_errno) { errno = boundary.open_errno; return nullptr; }
    return new fpga_t{id};
}
extern "C" void fpga_close(fpga_t* fpga)
{
    ++boundary.closes;
    delete fpga;
}
extern "C" int fpga_bl_h2c_ch(fpga_t*, unsigned channel, unsigned* words,
                              unsigned length, long long)
{
    check(channel == 0 && length == 8, "factory used IQ or non-control DMA");
    std::memcpy(boundary.request.data(), words, 32);
    ++boundary.requests;
    if (boundary.h2c_errno) { errno = boundary.h2c_errno; return -1; }
    return boundary.sent;
}
extern "C" int fpga_bl_c2h_ch(fpga_t*, unsigned channel, unsigned* words,
                              unsigned length, long long)
{
    check(channel == 0 && length == 8, "factory used IQ or non-control DMA");
    check(boundary.request[5] == protocol::target_sys &&
          protocol::get_u16(boundary.request.data(), 6) == protocol::opcode_get_info,
          "factory sent a configuration command during discovery/open");
    std::array<uint8_t, 32> reply{};
    std::memcpy(reply.data(), "U23R", 4);
    if (boundary.c2h_errno) { errno = boundary.c2h_errno; return -1; }
    reply[4] = boundary.version;
    reply[5] = protocol::target_sys;
    protocol::put_u16(reply, 6, boundary.status);
    protocol::put_u32(reply, 8, protocol::get_u32(boundary.request.data(), 8) + boundary.bad_seq);
    protocol::put_u16(reply, 12, protocol::opcode_get_info);
    protocol::put_u32(reply, 16, boundary.product);
    protocol::put_u32(reply, 20, 0x2052201e);
    protocol::put_u32(reply, 24, boundary.caps);
    protocol::put_u32(reply, 28, protocol::get_u32(boundary.request.data(), 16) ^ boundary.bad_nonce);
    std::memcpy(words, reply.data(), 32);
    return boundary.received;
}
#endif

int main() {
    try {
        for (const char* name : {"U230", "U230_PCIE"}) {
            auto d = sdr::api::Device::makeDevice(name, std::to_string(100000 + ::getpid()));
            check(bool(d), "U230 is missing from Device::makeDevice");
            check(d->get_device_name() == "U230", "wrong product identity");
        }
        std::cout << "PASS_LOCAL_FACTORY_REGISTRATION\n"; return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL_LOCAL_FACTORY_REGISTRATION " << error.what() << '\n'; return 1;
    }
}
