#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace sdr { namespace driver { namespace u230 {

// IQTAXI M300 wire compatibility without its transport backend.
enum class iq_error_code {
    short_header, bad_magic, bad_sid, bad_length, bad_mask, nonfinite_sample
};

inline const char* iq_error_text(iq_error_code code)
{
    switch (code) {
    case iq_error_code::short_header: return "incomplete U230 IQ header";
    case iq_error_code::bad_magic: return "invalid U230 IQ magic";
    case iq_error_code::bad_sid: return "invalid U230 IQ SID";
    case iq_error_code::bad_length: return "invalid U230 IQ packet length";
    case iq_error_code::bad_mask: return "invalid U230 IQ channel mask";
    case iq_error_code::nonfinite_sample: return "nonfinite U230 IQ sample";
    }
    return "invalid U230 IQ field";
}

struct iq_protocol_error : std::runtime_error {
    iq_error_code code;
    explicit iq_protocol_error(iq_error_code value)
        : std::runtime_error(iq_error_text(value)), code(value) {}
};

struct iq_header {
    uint32_t length;
    uint8_t sid;
    uint16_t seq;
    uint64_t timestamp;
};

inline void validate_iq_length(uint32_t length)
{
    if (length < 32 || length > 4096 || length % 16 != 0)
        throw iq_protocol_error(iq_error_code::bad_length);
}

inline uint64_t iq_load_le(const uint8_t* data, size_t bytes)
{
    uint64_t value = 0;
    for (size_t i = 0; i < bytes; ++i)
        value |= uint64_t(data[i]) << (8 * i);
    return value;
}

inline void iq_store_le(uint8_t* data, uint64_t value, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i)
        data[i] = uint8_t(value >> (8 * i));
}

inline void encode_iq_header(uint8_t* out, bool tx, const iq_header& header)
{
    validate_iq_length(header.length);
    if (header.sid != (tx ? 0 : 0xa0))
        throw iq_protocol_error(iq_error_code::bad_sid);
    iq_store_le(out, header.length, 3);
    out[3] = header.sid;
    iq_store_le(out + 4, header.seq, 2);
    iq_store_le(out + 6, tx ? 0x5504 : 0x5503, 2);
    iq_store_le(out + 8, header.timestamp, 8);
}

// Only the negotiated, open-ended RX pump may accept this SID.
constexpr uint8_t rx_gap_sid = 0xa1;

// available counts buffered header bytes; a complete payload is not required yet.
inline iq_header decode_iq_header(const uint8_t* in, size_t available, bool tx, bool allow_rx_gap = false)
{
    if (available < 16)
        throw iq_protocol_error(iq_error_code::short_header);
    if (iq_load_le(in + 6, 2) != (tx ? 0x5504u : 0x5503u))
        throw iq_protocol_error(iq_error_code::bad_magic);
    if (in[3] != (tx ? 0 : 0xa0) && !(allow_rx_gap && !tx && in[3] == rx_gap_sid))
        throw iq_protocol_error(iq_error_code::bad_sid);
    const auto length = uint32_t(iq_load_le(in, 3));
    validate_iq_length(length);
    return {length, in[3], uint16_t(iq_load_le(in + 4, 2)), iq_load_le(in + 8, 8)};
}

// RX: low I/high Q; TX: low Q/high I (M300 fill_packet wire order).
inline void encode_sc16(uint8_t* out, bool tx, int16_t i, int16_t q)
{
    iq_store_le(out, uint16_t(tx ? q : i), 2);
    iq_store_le(out + 2, uint16_t(tx ? i : q), 2);
}

inline int16_t iq_signed16(uint16_t value)
{
    return int16_t(value < 32768 ? int32_t(value) : int32_t(value) - 65536);
}

inline void decode_sc16(const uint8_t* in, bool tx, int16_t& i, int16_t& q)
{
    i = iq_signed16(uint16_t(iq_load_le(in + (tx ? 2 : 0), 2)));
    q = iq_signed16(uint16_t(iq_load_le(in + (tx ? 0 : 2), 2)));
}

inline int16_t cf32_to_sc16(float value)
{
    if (!std::isfinite(value))
        throw iq_protocol_error(iq_error_code::nonfinite_sample);
    if (value >= 1.f) return 32767;
    if (value <= -1.f) return -32767;
    return int16_t(value * 32767.f);
}

inline float sc16_to_cf32(int16_t value)
{
    return float(value) / 32768.f;
}

inline size_t samples_per_channel(uint32_t length, uint8_t mask)
{
    validate_iq_length(length);
    if (mask != 1 && mask != 3)
        throw iq_protocol_error(iq_error_code::bad_mask);
    return (length - 16) / (mask == 3 ? 8 : 4);
}

}}} // namespace sdr::driver::u230
