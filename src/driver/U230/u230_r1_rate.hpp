#pragma once
#include "sdr/api/U230StreamCapabilities.hpp"
#include <array>
#include <cstdint>
#include <stdexcept>

namespace sdr { namespace driver { namespace u230 {
constexpr uint32_t native_max_hz = api::U230StreamCapabilities::normal_rates_hz.maximum;
constexpr uint32_t r1_min_hz = api::U230StreamCapabilities::r1_rates_hz.minimum;
constexpr uint32_t r1_max_hz = api::U230StreamCapabilities::r1_rates_hz.maximum;
constexpr uint32_t r1_step_hz = api::U230StreamCapabilities::r1_rates_hz.step;
constexpr bool valid_r1_rate(uint32_t hz) {
    return hz >= r1_min_hz && hz <= r1_max_hz && hz % r1_step_hz == 0;
}

// Budget at least 1 ms per descriptor, rounded to 16-packet groups.
// With one descriptor in the consumer, 15 still cover a 9.4 ms stall.
constexpr uint32_t r1_rx_batch(uint32_t hz) {
    constexpr uint32_t group = 16 * 1020 * 1000;
    return 16 * ((hz + group - 1) / group);
}

// The FPGA always receives/sends a pair of consecutive RX1/TX1 samples.
// Below the HB2 bypass threshold use the native no-OS divider profiles.
// The 25 MHz ADC floor needs x12 below 3.125 MS/s. Above 40 MS/s
// DAC must run at ADC/2. Bypass always starts from the calibrated /8,x4
// chain, including when its half-rate base happens to be below 40 MS/s.
struct R1ClockPlan {
    std::array<uint32_t,6> rx, tx;
    bool bypass;
    uint8_t rx_filter, tx_filter; // applied lane + filter register bytes
};
inline R1ClockPlan r1_clock_plan(uint32_t hz) {
    if (!valid_r1_rate(hz))
        throw std::invalid_argument("U230 R1 requires 2084000..122880000 Hz in 1000 Hz steps");
    const bool bypass = hz > native_max_hz;
    const uint32_t base = bypass ? hz/2 : hz;
    const bool dec3 = base < 3125000;
    const uint32_t adc = (dec3 ? 12 : 8)*base;
    const bool half_dac = bypass || adc > 320000000;
    const uint32_t dac = half_dac ? adc/2 : adc;
    // BBPLL nominal range 715..1430 MHz with a power-of-two ADC divider.
    uint32_t pll = 2*adc;
    while (pll <= 715000000) pll *= 2;
    const uint8_t rx_filter = bypass ? 0x54 : dec3 ? 0x6c : 0x5c;
    const uint8_t tx_filter = bypass ? 0x50 : half_dac ? 0x58 : rx_filter;
    return {{pll,adc,4*base,2*base,base,base},
            {pll,dac,half_dac ? 2*base : 4*base,half_dac ? base : 2*base,base,base},
            bypass,rx_filter,tx_filter};
}
}}}
