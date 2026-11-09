#pragma once
#include <array>
#include <cstdint>
namespace sdr { namespace api {
struct U230Ad9361Options {
    uint32_t reference_clk_hz = 40000000;
    uint32_t sample_rate_hz = 61440000;
    uint32_t bandwidth_hz = 56000000;
    uint64_t rx_lo_hz = 2400000000ULL;
    uint64_t tx_lo_hz = 2400000000ULL;
    uint32_t pn_observation_ms = 1000;
};
struct U230Ad9361Report {
    uint32_t sample_rate_hz = 0;
    uint32_t tx_sample_rate_hz = 0;
    uint32_t rx_core_version = 0, tx_core_version = 0;
    uint32_t rx_core_status = 0, tx_core_status = 0;
    uint8_t product_id = 0, rx_delay = 0, tx_delay = 0;
    uint8_t rx_pll = 0, tx_pll = 0;
    // Sticky status OR over the entire observation: I0,Q0,I1,Q1.
    std::array<uint32_t,4> rx_pn_status{}, tx_pn_status{};
    std::array<uint32_t,4> rx_pn_negative_status{}, tx_pn_negative_status{};
    uint32_t observation_ms = 0;
};
}}
