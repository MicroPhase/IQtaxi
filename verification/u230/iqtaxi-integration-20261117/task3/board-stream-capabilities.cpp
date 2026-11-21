#include "sdr/api/DeviceCapabilities.hpp"
#include "src/driver/U230/u230_device_impl.hpp"
#include <iostream>
#include <stdexcept>
int main(){try {
    auto device=sdr::api::Device::makeDevice("U230","0");
    auto* backend=dynamic_cast<sdr::driver::u230_device_impl*>(device.get());
    auto* api=sdr::api::queryU230Capabilities(*device);
    if(!backend || !api) throw std::runtime_error("wrong factory backend");
    const auto info=backend->control_info();
    if(info.build_id!=0x2052201e)throw std::runtime_error("unexpected bit; no further tests");
    const auto c=api->getStreamCapabilities();
    std::cout<<"build="<<std::hex<<info.build_id<<" rx_version="<<c.rx_csr_version
        <<" rx_features="<<c.rx_features<<" tx_version="<<c.tx_csr_version<<" tx_features="<<c.tx_features<<std::dec
        <<" finite_rx="<<c.finite_rx<<" finite_tx="<<c.finite_tx<<" timed_rx="<<c.timed_rx<<" timed_tx="<<c.timed_tx
        <<" paired_mask2="<<c.paired_mask2<<" rx_source_unbounded="<<c.rx_source_unbounded<<" rx_source_stop="<<c.rx_source_stop
        <<" tx_source_stop="<<c.tx_source_stop<<" dma_cancel="<<c.dma_cancel<<" bounded_stop="<<c.bounded_stop
        <<" continuous_rx="<<c.continuous_rx<<" continuous_tx="<<c.continuous_tx<<" arbitrary_tail="<<c.arbitrary_tail
        <<" generic_streamers="<<c.generic_streamers<<'\n';
    if(!c.finite_rx || !c.finite_tx || !c.timed_rx || !c.timed_tx || !c.paired_mask2 ||
       !c.rx_source_unbounded || !c.rx_source_stop || c.tx_source_stop || c.dma_cancel || c.bounded_stop ||
       c.continuous_rx || c.continuous_tx || c.arbitrary_tail || c.generic_streamers)
        throw std::runtime_error("capability audit mismatch");
    for(unsigned i=0;i<10;++i) {
        auto again=api->getStreamCapabilities();
        if(again.rx_features!=c.rx_features || again.tx_features!=c.tx_features)
            throw std::runtime_error("unstable read-only CSR capabilities");
    }
    std::cout<<"PASS_BOARD_READ_ONLY_CAPABILITIES no RF init, IQ DMA, STOP or reset\n";
    return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
