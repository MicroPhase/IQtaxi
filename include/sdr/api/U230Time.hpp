#ifndef SDR_API_U230_TIME_HPP
#define SDR_API_U230_TIME_HPP
#include <cstdint>
#include <stdexcept>
#include <limits>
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
    const __uint128_t result=__uint128_t(value)*multiplier/divisor;
    if (result>std::numeric_limits<uint64_t>::max()) throw std::overflow_error("U230 time conversion overflow");
    return static_cast<uint64_t>(result);
}
inline uint64_t u230TicksToNanoseconds(uint64_t ticks,uint32_t rate) { return u230ScaleTime(ticks,1000000000,rate); }
inline uint64_t u230NanosecondsToTicks(uint64_t ns,uint32_t rate) {
    if (!rate) throw std::invalid_argument("U230 time conversion requires nonzero rate");
    return u230ScaleTime(ns,rate,1000000000);
}
}} // namespace sdr::api
#endif
