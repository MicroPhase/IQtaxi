#include "U230/u230_ad9361_controller.hpp"
#include "axi_adc_core.h"
#include <iostream>
#include <stdexcept>
using namespace sdr::driver;
void check(bool ok,const char* why) {if(!ok)throw std::runtime_error(why);}
int main() {
 try {
    check(!axi_adc_channel_status_failed(0x00040000u),"reserved channel status bit treated as PN failure");
    check(axi_adc_channel_status_failed(AXI_ADC_PN_ERR),"PN_ERR was not detected");
    check(axi_adc_channel_status_failed(AXI_ADC_PN_OOS),"PN_OOS was not detected");
    check(axi_adc_channel_status_failed(AXI_ADC_OVER_RANGE),"overrange was not detected");
    unsigned calls=0;
    u230_register_io io;
    io.read_axi=[&](uint32_t)->uint32_t{++calls;throw std::runtime_error("injected AXI failure");};
    io.write_axi=[&](uint32_t,uint32_t){++calls;};
    io.read_spi=[&](uint16_t)->uint8_t{++calls;return 0;};
    io.write_spi=[&](uint16_t,uint8_t){++calls;};
    u230_ad9361_controller c(io);
    sdr::api::U230Ad9361Options opts;
    for(auto rate:{0u,61440001u,100000000u}) {
        opts.sample_rate_hz=rate;
        try{c.initialize(opts);throw std::logic_error("invalid rate accepted");}catch(const std::invalid_argument&){}
        check(calls==0 && !c.initialized(),"invalid rate caused IO/state change");
    }
    // A public sample-rate request must not enter the experimental mode.
    opts={}; opts.sample_rate_hz=122880000;
    try { c.initialize(opts); throw std::logic_error("2x accepted as normal stream"); }
    catch(const std::invalid_argument&) {}
    try { c.probe_1r1t(opts,true); throw std::logic_error("invalid probe base rate"); }
    catch(const std::invalid_argument&) {}
    opts={};
    for(bool fast:{false,true}) {
        try { c.probe_1r1t(opts,fast); throw std::logic_error("missing PN reference"); }
        catch(const std::invalid_argument&) {}
    }
    try { c.prepare_r1_rx_probe(); throw std::logic_error("missing fast PN probe"); }
    catch (const std::invalid_argument&) {}
    for (auto route : {sdr::api::U230R1Route::Radio, sdr::api::U230R1Route::DigitalLoopback}) {
        try { c.enable_r1_tx(route); throw std::logic_error("uninitialized R1 TX enabled"); }
        catch (const std::runtime_error&) {}
    }
    check(calls==0 && !c.initialized(),"probe guard allowed RF access");
    opts={}; opts.reference_clk_hz=0;
    try{c.initialize(opts);throw std::logic_error("zero ref accepted");}catch(const std::invalid_argument&){}
    check(calls==0,"invalid reference caused IO");
    sdr::api::U230RfStreamOptions rf;
    bool rejected=false;
    try { c.configure_rf_stream(rf); }
    catch(const std::runtime_error&) { rejected=true; }
    check(rejected,"RF configure before init accepted");
    for(unsigned n=0;n<4;++n) {
        rf={};
        if(n==0)rf.rx_port=3;
        if(n==1)rf.tx_port=2;
        if(n==2)rf.rx_gain_db[1]=78;
        if(n==3)rf.tx_attenuation_mdB[1]=1;
        rejected=false;
        try { c.configure_rf_stream(rf); }
        catch(const std::invalid_argument&) { rejected=true; }
        check(rejected,"invalid RF options accepted");
    }
    check(calls==0,"uninitialized RF configure caused IO");
    opts={};
    for(unsigned n=0;n<2;++n) {
        try{c.initialize(opts);throw std::logic_error("transport failure accepted");}
        catch(const std::runtime_error& e){check(std::string(e.what()).find("board preflight")!=std::string::npos,"failure stage missing");}
        check(!c.initialized() && ad9361_noos_get_active_context()==nullptr,"failure leaked state/context");
    }
    check(calls==2,"failed operation silently retried");
    std::cout<<"PASS U230 initialization validation, retry state, stage and context cleanup\n";
 } catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
