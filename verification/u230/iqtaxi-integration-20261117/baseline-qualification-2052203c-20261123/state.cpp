#include "sdr/api/U230ControlDevice.hpp"
#include <iostream>
int main() {
    sdr::api::U230ControlDevice dev;
    std::cout << std::hex << "build=" << dev.info().build_id
              << " rx_status=" << dev.readAxi32(0x44a20008)
              << " tx_status=" << dev.readAxi32(0x44a20108) << " DAC=";
    for (unsigned i=0;i<4;++i) std::cout << dev.readAxi32(0x44a04418+i*0x40) << ' ';
    std::cout << '\n';
}
