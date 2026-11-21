#ifndef SDR_API_U230_STREAM_CAPABILITIES_HPP
#define SDR_API_U230_STREAM_CAPABILITIES_HPP
#include <cstdint>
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
};
}} // namespace sdr::api
#endif
