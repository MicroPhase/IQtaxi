#include "sdr/api/DeviceCapabilities.hpp"
#include <algorithm>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <chrono>
using namespace sdr::api;
void require(bool b,const char* m){if(!b)throw std::runtime_error(m);}
int main(){try{
    auto d=Device::makeDevice("U230","0");auto* c=queryU230Capabilities(*d);require(c,"capability missing");
    auto clock_sources=c->getClockSources();require(std::find(clock_sources.begin(),clock_sources.end(),U230ClockSource::External10MHz)==clock_sources.end(),"unrouted 10MHz exposed");
    auto t=c->getTimeContext();require(!t.snapshot.armed,"PPS unexpectedly armed");
    require(!t.rate_valid,"factory invented an RF sample rate");
    auto reference=c->getReferenceStatus();
    std::cout<<"PREFLIGHT tick="<<t.snapshot.tick<<" epoch="<<t.snapshot.epoch<<" clock_source="<<unsigned(reference.clock_source)<<" time_source="<<unsigned(t.snapshot.source)<<std::endl;
    U230Ad9361Options init;init.pn_observation_ms=1000;c->initializeRf(init);
    auto rf=c->getRfConfiguration();
    std::cout<<"RF_INITIAL rate="<<rf.sample_rate_hz<<" rx_lo="<<rf.rx_lo_hz<<" tx_lo="<<rf.tx_lo_hz<<" rx_bw="<<rf.rx_bandwidth_hz<<" tx_bw="<<rf.tx_bandwidth_hz<<" rx_gain="<<rf.rx_gain_db[0]<<','<<rf.rx_gain_db[1]<<" tx_atten="<<rf.tx_attenuation_mdB[0]<<','<<rf.tx_attenuation_mdB[1]<<" tx_enabled="<<rf.tx_enabled<<std::endl;
    require(!rf.tx_enabled&&rf.tx_attenuation_mdB[0]==89750&&rf.tx_attenuation_mdB[1]==89750,"initialization unmuted TX");
    rf.rx_gain_db={{20,25}};rf.tx_enabled=false;rf=c->configureRf(rf);
    require(rf.rx_gain_db[0]==20&&rf.rx_gain_db[1]==25,"channel gain readback mismatch");
    // No IQ DMA or RF enable; stopped retuning only, DAC stays zero.
    d->set_rx_freq(2300000000ULL,1);d->set_tx_freq(2500000000ULL,0);
    require(d->get_rx_freq(0)==2300000000ULL&&d->get_tx_freq(1)==2500000000ULL,"shared LO mismatch");
    auto before=c->getTimeContext().configuration_generation;
    d->setSampleRate(30720000);auto half=c->getTimeContext();
    require(half.sample_rate_hz==30720000&&!half.rate_valid&&half.configuration_generation>before,"rate did not invalidate time context");
    std::cout<<"RATE_CHANGE rate="<<half.sample_rate_hz<<" generation="<<half.configuration_generation<<" time_rate_valid="<<half.rate_valid<<std::endl;
    // Wall-clock sanity only, not a frequency accuracy/PPS lock claim.
    auto a=c->getTimeContext().snapshot.tick;auto wall=std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    auto b=c->getTimeContext().snapshot.tick;
    double elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-wall).count();
    double observed=double(b-a)/elapsed;
    require(observed>30720000*.9&&observed<30720000*1.1,"sample tick slope does not match configured rate");
    std::cout<<"TICK_RATE_SANITY configured=30720000 observed="<<observed<<" wall_seconds="<<elapsed<<std::endl;
    auto band=c->getRfConfiguration();band.rx_bandwidth_hz=band.tx_bandwidth_hz=20000000;
    band=c->configureRf(band);require(band.rx_bandwidth_hz==20000000&&band.tx_bandwidth_hz==20000000,"bandwidth application mismatch");
    c->setTimeNow(0x100000000ULL);require(c->getTimeContext().rate_valid,"explicit time load not recognized");
    d->setSampleRate(61440000);require(!c->getTimeContext().rate_valid,"restored rate reused old epoch");
    rf=c->getRfConfiguration();rf.rx_lo_hz=rf.tx_lo_hz=2400000000ULL;rf.rx_bandwidth_hz=rf.tx_bandwidth_hz=56000000;
    rf.rx_gain_db={{20,20}};rf.tx_attenuation_mdB={{89750,89750}};rf.tx_enabled=false;
    rf=c->configureRf(rf);c->setTimeNow(0);
    auto final=c->getTimeContext();require(final.rate_valid&&final.sample_rate_hz==61440000&&!final.snapshot.armed,"final RF/time mismatch");
    std::cout<<"PASS_BOARD_CAPABILITIES generation="<<final.configuration_generation<<" tick="<<final.snapshot.tick<<" rate="<<rf.sample_rate_hz<<" RX_GAIN=20,20 DAC_ZERO TX_ATTEN=89750,89750 NO_IQ_DMA NO_RF_ENABLE"<<std::endl;
    return 0;
}catch(const std::exception& e){std::cerr<<"FAIL_BOARD_CAPABILITIES "<<e.what()<<std::endl;return 1;}}
