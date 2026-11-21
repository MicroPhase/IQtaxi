#ifndef SDR_API_U230_REFERENCE_HPP
#define SDR_API_U230_REFERENCE_HPP
#include <cstdint>
namespace sdr { namespace api {
// Select a measurement/discipline reference; the local 40 MHz oscillator
// continues to clock the radio. External10MHz requires a future board route.
enum class U230ClockSource : uint32_t { Internal=0, GpsPps=1, ExternalPps=2, External10MHz=3 };
enum class U230ReferenceMode : uint32_t { Disabled=0, MeasureOnly=1, Automatic=2, Manual=3 };
struct U230ReferenceConfig {
    U230ClockSource clock_source = U230ClockSource::Internal;
    U230ReferenceMode mode = U230ReferenceMode::Disabled;
    uint16_t raw16 = 42580; // LTC2630 receives raw16 >> 4 (12 bits).
    uint16_t coarse_gain = 40, integral_gain = 1, proportional_gain = 32;
    uint16_t max_step = 512, min_raw16 = 0, max_raw16 = 65535;
    uint8_t lock_periods = 4;
};
struct U230ReferenceStatus {
    U230ClockSource clock_source = U230ClockSource::Internal;
    U230ReferenceMode mode = U230ReferenceMode::Disabled;
    uint32_t generation=0, period_cycles=0, dac_updates=0, reference_losses=0;
    int32_t frequency_error=0, phase_error=0; // signed local 40 MHz cycles
    uint16_t raw16=0;
    bool reference_clock_alive=false, source_present=false, enabled=false;
    bool tracking=false, control_locked=false, holdover=false;
    bool dac_code_known=false, dac_saturated=false, dac_busy=false;
    // No GPS UART/UTC status in this ABI. Never inferred from PPS/loop lock.
    bool gps_lock_known=false, utc_valid=false;
};
}} // namespace sdr::api
#endif
