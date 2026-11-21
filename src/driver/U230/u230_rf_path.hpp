#pragma once
#include "u230_noos_platform.hpp"
#include <stdexcept>

namespace sdr { namespace driver {
// Caller disables AD9361 BIST/loopback through no-OS before selecting the FPGA
// path. RX is signed, sign-extended 12-bit in SC16; TX consumes SC16 bits 15:4.
// Four channels here mean I0/Q0/I1/Q1; RF remains 2R2T regardless of host mask.
inline void configure_u230_rf_data_path(const u230_register_io& io, bool tx_enable)
{
    constexpr uint32_t rx_base=0x44a00000, tx_base=0x44a04000;
    if(io.read_spi(0x3f4)!=0 || (io.read_spi(0x3f5)&0x81)!=0)
        throw std::runtime_error("RF path requires disabled BIST and digital loopback");
    const uint32_t source=tx_enable ? 2 : 3; // ADI DMA/zero source enum.
    for(unsigned c=0;c<4;++c) {
        io.write_axi(rx_base+0x400+c*0x40,0x51); // enable + format enable/signext
        io.write_axi(rx_base+0x418+c*0x40,0); // ADC pins, clear FPGA DAC->ADC source
        io.write_axi(tx_base+0x414+c*0x40,0); // disable FPGA IQ correction
        io.write_axi(tx_base+0x418+c*0x40,source);
    }
    io.write_axi(tx_base+0x44,1); // DAC sync pulse after all four source writes.
    for(unsigned c=0;c<4;++c) {
        if(io.read_axi(rx_base+0x400+c*0x40)!=0x51 ||
           io.read_axi(rx_base+0x418+c*0x40)!=0 ||
           io.read_axi(tx_base+0x414+c*0x40)!=0 ||
           io.read_axi(tx_base+0x418+c*0x40)!=source)
            throw std::runtime_error("RF ADC/DAC data path register readback mismatch");
    }
}
}}
