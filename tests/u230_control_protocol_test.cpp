#include "../src/driver/U230/u230_control_protocol.hpp"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

using namespace sdr::driver::u230;

namespace {

void expect(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}

template <typename Fn>
void expect_protocol_error(Fn&& fn, const char* message)
{
    try {
        fn();
    } catch (const protocol_error&) {
        return;
    }
    throw std::runtime_error(message);
}

std::array<uint8_t, 32> valid_response()
{
    return {{'U', '2', '3', 'R', 1, 1, 0, 0,
             0x78, 0x56, 0x34, 0x12, 3, 0, 0, 0,
             0x44, 0x33, 0x22, 0x11, 0x88, 0x77, 0x66, 0x55,
             0xcc, 0xbb, 0xaa, 0x99, 0, 0, 0, 0}};
}

void test_request_encoding()
{
    request value{};
    value.target = target_local;
    value.opcode = opcode_write32;
    value.seq = 0x12345678;
    value.address = 0x10;
    value.args = {{0xa55a1234, 0, 0, 0}};

    const auto bytes = encode_request(value);
    const std::array<uint8_t, 32> expected{{
        'U', '2', '3', 'C', 1, 1, 2, 0,
        0x78, 0x56, 0x34, 0x12, 0x10, 0, 0, 0,
        0x34, 0x12, 0x5a, 0xa5, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0}};
    expect(bytes == expected, "request wire bytes mismatch");
}

void test_response_decoding()
{
    auto bytes = valid_response();
    const auto value = decode_response(bytes.data(), bytes.size(),
                                       0x12345678, target_local, opcode_read32);
    expect(value.values[0] == 0x11223344, "response value0 mismatch");
    expect(value.values[1] == 0x55667788, "response value1 mismatch");
    expect(value.values[2] == 0x99aabbcc, "response value2 mismatch");
    expect(value.values[3] == 0, "response value3 mismatch");
}

void test_response_rejects_invalid_identity()
{
    auto bytes = valid_response();
    auto bad = bytes;
    bad[0] = 'X';
    expect_protocol_error([&] { decode_response(bad.data(), bad.size(), 0x12345678, target_local, opcode_read32); }, "bad magic accepted");
    bad = bytes; bad[4] = 2;
    expect_protocol_error([&] { decode_response(bad.data(), bad.size(), 0x12345678, target_local, opcode_read32); }, "bad version accepted");
    bad = bytes; bad[14] = 1;
    expect_protocol_error([&] { decode_response(bad.data(), bad.size(), 0x12345678, target_local, opcode_read32); }, "nonzero reserved accepted");
    bad = bytes; bad[8] ^= 1;
    expect_protocol_error([&] { decode_response(bad.data(), bad.size(), 0x12345678, target_local, opcode_read32); }, "wrong sequence accepted");
    bad = bytes; bad[5] = target_sys;
    expect_protocol_error([&] { decode_response(bad.data(), bad.size(), 0x12345678, target_local, opcode_read32); }, "wrong target accepted");
    bad = bytes; bad[12] = 2;
    expect_protocol_error([&] { decode_response(bad.data(), bad.size(), 0x12345678, target_local, opcode_read32); }, "wrong opcode accepted");
    expect_protocol_error([&] { decode_response(bytes.data(), bytes.size() - 1, 0x12345678, target_local, opcode_read32); }, "short response accepted");
}

void test_response_preserves_firmware_status()
{
    auto bytes = valid_response();
    bytes[6] = 5;
    const auto decoded = decode_response(bytes.data(), bytes.size(), 0x12345678, target_local, opcode_read32);
    expect(decoded.status == 5, "remote status was not preserved for API policy");
}

} // namespace

int main()
{
    try {
        test_request_encoding();
        test_response_decoding();
        test_response_rejects_invalid_identity();
        test_response_preserves_firmware_status();
    } catch (const std::exception& error) {
        std::cerr << "FAIL_U230_CONTROL_PROTOCOL " << error.what() << '\n';
        return 1;
    }
    std::cout << "PASS_U230_CONTROL_PROTOCOL cases=4\n";
    return 0;
}
