#ifndef SDR_API_U230_STREAM_CAPABILITIES_HPP
#define SDR_API_U230_STREAM_CAPABILITIES_HPP
#include "DeviceProfile.hpp"
#include <cstdint>
#include <stdexcept>
namespace sdr { namespace api {
// Capability, NOT readiness or a cancellation promise. Finite flags describe
// the dedicated U230ControlDevice APIs; they do not enable Device streamers.
// Source STOP and driver DMA cancellation are different operations.
struct U230StreamCapabilities {
    uint32_t rx_csr_version = 0, rx_features = 0;
    uint32_t tx_csr_version = 0, tx_features = 0;
    bool finite_rx = false, finite_tx = false;
    bool timed_rx = false, timed_tx = false;
    bool paired_mask2 = false;
    bool rx_source_unbounded = false, rx_source_stop = false;
    bool tx_source_stop = false;
    // Closed for the audited current host/ring ABI, regardless of CSR bits.
    bool dma_cancel = false, bounded_stop = false;
    bool continuous_rx = false, continuous_tx = false;
    bool arbitrary_tail = false, generic_streamers = false;

    static constexpr NumericRange normal_rates_hz{2083334, 61440000, 1};
    static constexpr NumericRange r1_rates_hz{2084000, 122880000, 1000};

    // R1 consumes two adjacent time samples on physical channel 0 per radio
    // frame. Both CSR banks must agree; no new layout or ABI fields.
    bool r1_rx() const {
        return rx_csr_version == 2 && (rx_features & 0x17603u) == 0x16603u;
    }
    bool r1_rx_only() const {
        return r1_rx() && tx_csr_version == 0 && tx_features == 0;
    }
    bool r1_duplex() const {
        return r1_rx() && tx_csr_version == 2 && (tx_features & 0x277u) == 0x267u;
    }

    // RX bit 17 advertises the format CSR; both banks must describe
    // the same current format. Never infer switchability from the rate.
    bool unified() const {
        return rx_csr_version == 2 && tx_csr_version == 2 && (rx_features & 0x20000u) &&
               (r1_duplex() || ((rx_features & 0x17e03u) == 0x7e03u &&
                                (tx_features & 0x27fu) == 0x7fu));
    }

    // Nominal Device::setSampleRate input grid. The common 61.44 MHz
    // endpoint is not sufficient to identify the physical lane mode.
    NumericRange sampleRateRange() const {
        if (r1_rx_only() || r1_duplex()) return r1_rates_hz;
        if ((rx_features & 0x10000u) || (tx_features & 0x200u) ||
            rx_csr_version > 2 || tx_csr_version > 2)
            throw std::runtime_error("U230 unknown or mismatched sample-rate capabilities");
        return normal_rates_hz;
    }
};
}} // namespace sdr::api
#endif
