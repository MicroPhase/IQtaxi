#ifndef SDR_API_U230_TIME_HPP
#define SDR_API_U230_TIME_HPP
#include <cstdint>
#include <stdexcept>
#include <limits>
#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif
namespace sdr { namespace api {
enum class U230PpsSource : uint32_t { Disabled = 0, External = 1, Gps = 2, Internal = 3 };
// Coherent link-domain snapshot. Tick units are per-channel sample instants,
// not ns/UTC, PCIe words or DMA completions. Digital, not antenna, boundary.
// PPS routing/edge presence is NOT a GPS lock/frequency/UTC validity claim.
struct U230TimeSnapshot {
    uint64_t tick = 0;
    uint64_t last_pps_tick = 0;
    uint32_t epoch = 0;
    uint32_t pps_count = 0; // uint32 wrap; resets on explicit source selection
    U230PpsSource source = U230PpsSource::Disabled;
    bool applied_record_supported = false;
    uint32_t applied_count = 0, applied_epoch = 0;
    uint64_t applied_tick = 0;
    bool armed = false;
    bool last_pps_valid = false;
    bool external_pps_routed = false, gps_pps_routed = false;
    bool external_level = false, gps_level = false;
};
struct U230TimeToken {
    uint32_t applied_count=0, epoch=0;
    uint64_t target_tick=0;
};
// Checked integer conversions, rounded toward zero. Rate is the per-channel
// rate of the epoch being interpreted; changing it never relabels old ticks.
inline uint64_t u230ScaleTime(uint64_t value, uint64_t multiplier, uint64_t divisor) {
    if (!divisor) throw std::invalid_argument("U230 time conversion requires nonzero rate");
#if defined(_MSC_VER) && defined(_M_X64)
    uint64_t high;
    const auto low = _umul128(value, multiplier, &high);
    if (high >= divisor) throw std::overflow_error("U230 time conversion overflow");
    uint64_t remainder;
    return _udiv128(high, low, divisor, &remainder);
#elif defined(__SIZEOF_INT128__)
    const __uint128_t result=__uint128_t(value)*multiplier/divisor;
    if (result>std::numeric_limits<uint64_t>::max()) throw std::overflow_error("U230 time conversion overflow");
    return static_cast<uint64_t>(result);
#else
    // MSVC Win32 has neither a native 128-bit type nor the x64 intrinsics.
    const uint64_t a0 = uint32_t(value), a1 = value >> 32;
    const uint64_t b0 = uint32_t(multiplier), b1 = multiplier >> 32;
    const uint64_t p0 = a0 * b0, p1 = a0 * b1, p2 = a1 * b0;
    const uint64_t middle = (p0 >> 32) + uint32_t(p1) + uint32_t(p2);
    uint64_t remainder = a1 * b1 + (p1 >> 32) + (p2 >> 32) + (middle >> 32);
    if (remainder >= divisor) throw std::overflow_error("U230 time conversion overflow");
    const uint64_t low = (middle << 32) | uint32_t(p0);
    if (!remainder) return low / divisor;
    uint64_t quotient = 0;
    for (int bit = 63; bit >= 0; --bit) {
        const bool carry = (remainder >> 63) != 0;
        remainder = (remainder << 1) | ((low >> bit) & 1);
        if (carry || remainder >= divisor) {
            remainder -= divisor;
            quotient |= uint64_t(1) << bit;
        }
    }
    return quotient;
#endif
}
inline uint64_t u230TicksToNanoseconds(uint64_t ticks,uint32_t rate) { return u230ScaleTime(ticks,1000000000,rate); }
inline uint64_t u230NanosecondsToTicks(uint64_t ns,uint32_t rate) {
    if (!rate) throw std::invalid_argument("U230 time conversion requires nonzero rate");
    return u230ScaleTime(ns,rate,1000000000);
}
}} // namespace sdr::api
#endif
