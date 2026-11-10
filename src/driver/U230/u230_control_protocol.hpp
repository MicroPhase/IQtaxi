#ifndef IQTAXI_U230_CONTROL_PROTOCOL_HPP
#define IQTAXI_U230_CONTROL_PROTOCOL_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace sdr { namespace driver { namespace u230 {

constexpr std::size_t packet_bytes = 32;
constexpr uint8_t protocol_version = 1;
constexpr uint8_t target_sys = 0;
constexpr uint8_t target_local = 1;
constexpr uint8_t target_axi = 0x20;
constexpr uint8_t target_spi = 0x21;
constexpr uint16_t opcode_nop = 0x0000;
constexpr uint16_t opcode_get_info = 0x0001;
constexpr uint16_t opcode_write32 = 0x0002;
constexpr uint16_t opcode_read32 = 0x0003;
constexpr uint16_t opcode_get_status = 0x0010;
constexpr uint16_t status_ok = 0;
constexpr uint16_t status_unsupported = 4;
constexpr uint16_t status_bad_address = 5;
constexpr uint16_t status_timeout = 8;
constexpr uint16_t status_axi_error = 9;
constexpr uint16_t status_not_ready = 10;
constexpr uint16_t status_bad_argument = 11;
constexpr uint32_t capability_control = 1u << 0;
constexpr uint32_t capability_local = 1u << 1;
constexpr uint32_t capability_spi = 1u << 2;
constexpr uint32_t capability_axi = 1u << 3;
constexpr uint32_t axi_ad9361_base = 0x44a00000;
constexpr uint32_t axi_ad9361_last = 0x44a0ffff;
constexpr uint32_t axi_rf_base = 0x44a10000;
constexpr uint32_t axi_rf_last = 0x44a1ffff;
constexpr uint32_t axi_stream_base = 0x44a20000;
constexpr uint32_t axi_stream_last = 0x44a2ffff;
constexpr uint32_t product_u230 = 0x30333255;

constexpr uint32_t reg_product = 0x0000;
constexpr uint32_t reg_build_id = 0x0004;
constexpr uint32_t reg_capabilities = 0x0008;
constexpr uint32_t reg_status = 0x000c;
constexpr uint32_t reg_scratch = 0x0010;
constexpr uint32_t reg_protocol_error_count = 0x0014;
constexpr uint32_t reg_response_count = 0x0018;

class protocol_error : public std::runtime_error {
public:
    explicit protocol_error(const std::string& message) : std::runtime_error(message) {}
};

struct request {
    uint8_t target = target_sys;
    uint16_t opcode = opcode_nop;
    uint32_t seq = 0;
    uint32_t address = 0;
    std::array<uint32_t, 4> args{{0, 0, 0, 0}};
};

struct response {
    uint8_t target = 0;
    uint16_t status = 0;
    uint32_t seq = 0;
    uint16_t opcode = 0;
    std::array<uint32_t, 4> values{{0, 0, 0, 0}};
};

inline void put_u16(std::array<uint8_t, packet_bytes>& out, std::size_t offset, uint16_t value)
{
    out[offset] = static_cast<uint8_t>(value);
    out[offset + 1] = static_cast<uint8_t>(value >> 8);
}

inline void put_u32(std::array<uint8_t, packet_bytes>& out, std::size_t offset, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        out[offset + i] = static_cast<uint8_t>(value >> (8u * i));
    }
}

inline uint16_t get_u16(const uint8_t* data, std::size_t offset)
{
    return static_cast<uint16_t>(data[offset]) |
           static_cast<uint16_t>(static_cast<uint16_t>(data[offset + 1]) << 8);
}

inline uint32_t get_u32(const uint8_t* data, std::size_t offset)
{
    return static_cast<uint32_t>(data[offset]) |
           (static_cast<uint32_t>(data[offset + 1]) << 8) |
           (static_cast<uint32_t>(data[offset + 2]) << 16) |
           (static_cast<uint32_t>(data[offset + 3]) << 24);
}

inline std::array<uint8_t, packet_bytes> encode_request(const request& value)
{
    std::array<uint8_t, packet_bytes> out{};
    out[0] = 'U'; out[1] = '2'; out[2] = '3'; out[3] = 'C';
    out[4] = protocol_version;
    out[5] = value.target;
    put_u16(out, 6, value.opcode);
    put_u32(out, 8, value.seq);
    put_u32(out, 12, value.address);
    for (std::size_t i = 0; i < value.args.size(); ++i) {
        put_u32(out, 16 + i * 4, value.args[i]);
    }
    return out;
}

inline response decode_response(const uint8_t* data,
                                std::size_t size,
                                uint32_t expected_seq,
                                uint8_t expected_target,
                                uint16_t expected_opcode)
{
    if (data == nullptr || size != packet_bytes) {
        throw protocol_error("U230 response must be exactly 32 bytes");
    }
    if (data[0] != 'U' || data[1] != '2' || data[2] != '3' || data[3] != 'R') {
        throw protocol_error("U230 response magic mismatch");
    }
    if (data[4] != protocol_version) {
        throw protocol_error("U230 response version mismatch");
    }

    response value{};
    value.target = data[5];
    value.status = get_u16(data, 6);
    value.seq = get_u32(data, 8);
    value.opcode = get_u16(data, 12);
    if (get_u16(data, 14) != 0) {
        throw protocol_error("U230 response reserved field is nonzero");
    }
    for (std::size_t i = 0; i < value.values.size(); ++i) {
        value.values[i] = get_u32(data, 16 + i * 4);
    }
    if (value.seq != expected_seq) throw protocol_error("U230 response sequence mismatch");
    if (value.target != expected_target) throw protocol_error("U230 response target mismatch");
    if (value.opcode != expected_opcode) throw protocol_error("U230 response opcode mismatch");
    return value;
}

}}} // namespace sdr::driver::u230

#endif
