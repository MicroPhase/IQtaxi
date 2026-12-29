#pragma once
#include "sdr/api/U230StreamCapabilities.hpp"
namespace sdr { namespace driver { namespace u230 {
inline bool supports_ordered_tx_stop(uint32_t version, uint32_t features) {
    return version == 2 && (features & 0x67) == 0x67;
}

// Only decode audited versions. Never infer new opcodes, cancellation, public
// continuous streaming or partial-packet semantics from unknown feature bits.
inline api::U230StreamCapabilities decode_stream_capabilities(
        uint32_t rx_version,uint32_t rx_features,uint32_t tx_version,uint32_t tx_features) {
    api::U230StreamCapabilities c;
    c.rx_csr_version=rx_version;c.rx_features=rx_features;
    c.tx_csr_version=tx_version;c.tx_features=tx_features;
    c.finite_rx=rx_version==2 && (rx_features&0x603)==0x603;
    c.finite_tx=(tx_version==1 || tx_version==2) && (tx_features&7)==7;
    c.timed_rx=c.finite_rx && (rx_features&0x2000)!=0;
    c.timed_tx=c.finite_tx;
    c.paired_mask2=c.finite_rx && c.finite_tx &&
        (rx_features&0x1800)==0x1800 && (tx_features&0x18)==0x18;
    c.rx_source_unbounded=c.finite_rx;
    c.rx_source_stop=c.finite_rx;
    c.tx_source_stop=supports_ordered_tx_stop(tx_version, tx_features);
    if ((rx_features & 0x10000u) || (tx_features & 0x200u)) {
        c.paired_mask2 = false;
        if (!c.r1_duplex()) c.finite_tx = c.timed_tx = c.tx_source_stop = false;
    }
    return c;
}
}}}
