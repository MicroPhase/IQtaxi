#include "sdr/api/U230ControlDevice.hpp"
#include <iostream>
#include <stdexcept>
int main() {
 try {
    sdr::api::U230ControlDevice d;
    const auto bist=d.readSpi8(0x3f4), loop=d.readSpi8(0x3f5);
    if(bist!=0 || (loop&1)) throw std::runtime_error("BIST/loopback not restored");
    std::cout<<"bist=0x"<<std::hex<<unsigned(bist)<<" observe=0x"<<unsigned(loop)<<'\n';
    for(unsigned c=0;c<4;++c) {
        auto pn=d.readAxi32(0x44a00418+c*0x40);
        auto source=d.readAxi32(0x44a04418+c*0x40);
        if(((pn>>16)&15)!=0 || (source&15)!=3) throw std::runtime_error("PN/DAC source not restored");
        std::cout<<"component="<<c<<" adc_pn_control=0x"<<pn<<" dac_datasel=0x"<<source<<'\n';
    }
    auto errors=d.peek(0x14); if(errors!=0) throw std::runtime_error("nonzero protocol errors");
    std::cout<<"protocol_errors="<<std::dec<<errors<<" response_count="<<d.peek(0x18)<<'\n';
    std::cout<<"PASS_U230_RESTORED_STATE\n";
 } catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<'\n';return 1;}
}
