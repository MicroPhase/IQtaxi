#pragma once
#include <array>
#include <cstdint>
namespace sdr { namespace api {
// Maximum difference between a requested center and the internal RFPLL
// readback. At <=80.008 MHz reference and VCO divider >=2 the fractional
// rounding error is <=80.008e6/(2*8388593*2) Hz (<2.39). Truncating to the
// even-Hz readback grid can place it 4 Hz below the programmed even LO.
// Rounding the original request to that grid contributes at most 1 Hz.
constexpr double u230_max_lo_residual_hz = 5.0;

// Requested/applied RF configuration; rate and each direction's LO/bandwidth
// are shared by both physical channels. Signed RX dB, TX milli-dB.
struct U230RfConfiguration {
    uint32_t sample_rate_hz = 61440000;
    uint64_t rx_lo_hz = 2400000000ULL, tx_lo_hz = 2400000000ULL;
    uint32_t rx_bandwidth_hz = 56000000, tx_bandwidth_hz = 56000000;
    uint32_t rx_port = 0, tx_port = 0;
    std::array<int32_t,2> rx_gain_db{{20,20}};
    std::array<uint32_t,2> tx_attenuation_mdB{{89750,89750}};
    bool tx_enabled = false; // DAC zero by default; never enabled by a getter.
};
// Explicit idle-only route change after R1 calibration. Muting is always
// available through muteRfTx(); internal loopback keeps TX1 at 89.75 dB.
enum class U230R1Route { DigitalLoopback, Radio };
// Physical LVDS format, independent of the streamer's logical mask.
enum class U230PhysicalMode { Dual, Single };
struct U230Ad9361Options {
    uint32_t reference_clk_hz = 40000000;
    uint32_t sample_rate_hz = 61440000;
    uint32_t bandwidth_hz = 56000000;
    uint64_t rx_lo_hz = 2400000000ULL;
    uint64_t tx_lo_hz = 2400000000ULL;
    uint32_t pn_observation_ms = 1000;
};
// Applied after initializeAd9361 and before starting either IQ direction.
// LO, bandwidth and sample rate are set by U230Ad9361Options during init.
struct U230RfStreamOptions {
    uint32_t rx_port = 0; // AD9361 A/B/C balanced = 0/1/2; board mapping is external.
    uint32_t tx_port = 0; // AD9361 TXA/TXB = 0/1.
    std::array<int32_t,2> rx_gain_db{{20,20}}; // Manual gain; no-OS checks LO-specific limits.
    std::array<uint32_t,2> tx_attenuation_mdB{{60000,60000}}; // 250 mdB steps.
    bool tx_enable = false; // false selects DAC zero and 89.75 dB attenuation.
};
struct U230RfStreamReport {
    uint64_t rx_lo_hz = 0, tx_lo_hz = 0;
    uint32_t rx_bandwidth_hz = 0, tx_bandwidth_hz = 0;
    uint32_t rx_port = 0, tx_port = 0, ensm_mode = 0;
    std::array<int32_t,2> rx_gain_db{};
    std::array<uint32_t,2> tx_attenuation_mdB{};
    bool tx_enabled = false;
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
