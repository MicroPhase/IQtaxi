#include "U230/u230_rf_path.hpp"
#include <map>
#include <stdexcept>
#include <iostream>
using namespace sdr::driver;
int main() {
    try {
        std::map<uint32_t,uint32_t> registers;
        // Simulate a preceding diagnostic session selecting FPGA DAC->ADC loopback.
        for(unsigned c=0;c<4;++c)registers[0x44a00418+c*0x40]=0x00090001;
        u230_register_io io;
        io.write_axi=[&](uint32_t a,uint32_t v){registers[a]=v;};
        io.read_axi=[&](uint32_t a){return registers[a];};
        io.read_spi=[](uint16_t){return uint8_t(0);};
        // Real data-path setup, only the physical register boundary is replaced.
        configure_u230_rf_data_path(io,true);
        for(unsigned c=0;c<4;++c) {
            if(registers.at(0x44a00400+c*0x40)!=0x51 || registers.at(0x44a00418+c*0x40)!=0 ||
               registers.at(0x44a04418+c*0x40)!=2 || registers.at(0x44a04414+c*0x40)!=0)
                throw std::runtime_error("RF source or sample format wrong");
        }
        configure_u230_rf_data_path(io,false);
        for(unsigned c=0;c<4;++c)if(registers.at(0x44a04418+c*0x40)!=3)
            throw std::runtime_error("RX-only did not select DAC zero");
        for(unsigned fault=0;fault<4;++fault) {
            auto broken=io;
            if(fault==0)broken.read_axi=[](uint32_t){return 0u;};
            if(fault==1)broken.read_spi=[](uint16_t a){return uint8_t(a==0x3f4 ? 1 : 0);};
            if(fault==2)broken.read_spi=[](uint16_t a){return uint8_t(a==0x3f5 ? 1 : 0);};
            if(fault==3)broken.read_axi=[&](uint32_t a){return a==0x44a004d8 ? 1u : registers[a];};
            bool rejected=false;
            try {configure_u230_rf_data_path(broken,true);}
            catch(const std::runtime_error&){rejected=true;}
            if(!rejected)throw std::runtime_error("unverified RF path accepted");
        }
        std::cout<<"PASS U230 RF data path: four lanes, zero/DMA sources, BIST/loopback/readback rejection\n";
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
