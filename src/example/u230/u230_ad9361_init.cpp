#include "sdr/api/U230ControlDevice.hpp"
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
namespace {
uint32_t number(const char* text) {
    std::string s(text);size_t used=0;const auto v=std::stoull(s,&used,0);
    if(used!=s.size() || v>std::numeric_limits<uint32_t>::max()) throw std::invalid_argument("invalid numeric argument: "+s);
    return uint32_t(v);
}
}
int main(int argc,char** argv) {
 try {
    if(argc==3 && std::string(argv[1])=="--run" && std::string(argv[2])=="--probe-1r1t-rx") {
        sdr::api::U230ControlDevice device(0);
        std::cout<<std::unitbuf<<"U230_R1_RX_BEGIN build_id=0x"<<std::hex<<device.info().build_id<<std::dec<<'\n';
        const auto r=device.probePhysical1R1TRx();
        std::cout<<"PASS_U230_R1_RX samples="<<r.samples_per_channel<<" packets="<<r.packets
                 <<" first="<<r.first_tick<<" last="<<r.last_tick<<" dmas="<<r.dma_count
                 <<" fifo_peak="<<r.fpga_queue_high_water<<" max_service_ns="<<r.max_reissue_gap_ns<<'\n';
        return 0;
    }
    if(argc==3 && std::string(argv[1])=="--run" &&
       (std::string(argv[2])=="--probe-1r1t" || std::string(argv[2])=="--probe-1r1t-2x")) {
        const bool fast=std::string(argv[2])=="--probe-1r1t-2x";
        sdr::api::U230ControlDevice device(0);
        std::cout<<std::unitbuf<<"U230_R1_BEGIN build_id=0x"<<std::hex<<device.info().build_id<<std::dec<<'\n';
        device.probePhysical1R1T(fast);
        std::cout<<"PASS_U230_PHYSICAL_1R1T_PN double_rate="<<fast<<'\n';
        return 0;
    }
    sdr::api::U230Ad9361Options options;int id=0;unsigned repeat=1;bool run=false;
    for(int i=1;i<argc;++i) {
        const std::string arg=argv[i];
        if(arg=="--help") {
            std::cout<<"U230 AD9361 2R2T LVDS initialization and four-component PN test\n"
                     <<"Usage: "<<argv[0]<<" --run [--id N] [--rate HZ] [--reference HZ] [--observe-ms N] [--repeat N]\n"
                     <<"Or: "<<argv[0]<<" --run --probe-1r1t (device 0, 61.44 MS/s, 2R2T -> 1R1T -> 2R2T PN only)\n"
                     <<"Or: "<<argv[0]<<" --run --probe-1r1t-2x (also test experimental 122.88 MS/s PN before restore)\n"
                     <<"Or: "<<argv[0]<<" --run --probe-1r1t-rx (R1 RX-only FPGA, 2x PN and 4096 timed SC16 packets)\n"
                     <<"--run performs SPI/AXI writes, initializes both RF paths, scans 25/40/61.44 MSPS,\n"
                     <<"and observes RX PRBS / TX internal PN loopback at the requested final rate.\n"
                     <<"Only --probe-1r1t-rx starts RX DMA. External DAC inputs are zero; TX attenuation is 89.75 dB.\n";
            return 0;
        }
        if(arg=="--run") run=true;
        else if(i+1<argc && arg=="--id") {auto v=number(argv[++i]);if(v>INT32_MAX)throw std::invalid_argument("id too large");id=v;}
        else if(i+1<argc && arg=="--rate") options.sample_rate_hz=number(argv[++i]);
        else if(i+1<argc && arg=="--reference") options.reference_clk_hz=number(argv[++i]);
        else if(i+1<argc && arg=="--observe-ms") options.pn_observation_ms=number(argv[++i]);
        else if(i+1<argc && arg=="--repeat") repeat=number(argv[++i]);
        else throw std::invalid_argument("unknown/incomplete argument: "+arg);
    }
    if(!run) throw std::invalid_argument("explicit --run is required; use --help");
    if(repeat==0 || repeat>100) throw std::invalid_argument("repeat must be 1..100");
    sdr::api::U230ControlDevice device(id);
    std::cout<<std::unitbuf<<"device=U230 build_id=0x"<<std::hex<<device.info().build_id<<std::dec<<'\n';
    for(unsigned n=1;n<=repeat;++n) {
        std::cout<<"iteration="<<n<<"/"<<repeat<<'\n';
        const auto r=device.initializeAd9361(options);
        std::cout<<"PASS_U230_AD9361_INIT iteration="<<n<<" rate="<<r.sample_rate_hz<<" tx_rate="<<r.tx_sample_rate_hz
                 <<" observation_ms_each="<<r.observation_ms<<" product_id=0x"<<std::hex<<unsigned(r.product_id)
                 <<" rx_version=0x"<<r.rx_core_version<<" tx_version=0x"<<r.tx_core_version
                 <<" rx_delay=0x"<<unsigned(r.rx_delay)<<" tx_delay=0x"<<unsigned(r.tx_delay)
                 <<" rx_pll=0x"<<unsigned(r.rx_pll)<<" tx_pll=0x"<<unsigned(r.tx_pll)
                 <<" rx_status=0x"<<r.rx_core_status<<" tx_status=0x"<<r.tx_core_status<<std::dec<<'\n';
    }
    return 0;
 } catch(const std::exception& e) {std::cerr<<"FAIL_U230_AD9361_INIT "<<e.what()<<'\n';return 1;}
}
