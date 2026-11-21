#include "sdr/api/U230ControlDevice.hpp"
#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
using namespace sdr::api;
namespace {
uint64_t number(const std::string& s,uint64_t max) {
    size_t n=0;if(s.empty()||s[0]=='-')throw std::invalid_argument("expected unsigned value");
    auto v=std::stoull(s,&n,0);if(n!=s.size()||v>max)throw std::invalid_argument("value out of range");return v;
}
void show(U230ControlDevice& d) {
    auto s=d.getReferenceStatus();auto t=d.getTimeSnapshot();
    std::cout<<"REFERENCE generation="<<s.generation<<" clock="<<unsigned(s.clock_source)<<" mode="<<unsigned(s.mode)
        <<" alive="<<s.reference_clock_alive<<" present="<<s.source_present<<" tracking="<<s.tracking<<" locked="<<s.control_locked
        <<" holdover="<<s.holdover<<" raw16="<<s.raw16<<" code12="<<(s.raw16>>4)<<" known="<<s.dac_code_known
        <<" saturated="<<s.dac_saturated<<" busy="<<s.dac_busy<<" period="<<s.period_cycles<<" freq_cycles="<<s.frequency_error
        <<" phase_cycles="<<s.phase_error<<" updates="<<s.dac_updates<<" losses="<<s.reference_losses
        <<" time_source="<<unsigned(t.source)<<" tick="<<t.tick<<" epoch="<<t.epoch<<" armed="<<t.armed<<" pps_count="<<t.pps_count
        <<" last_pps="<<t.last_pps_tick<<" applied_count="<<t.applied_count<<" applied_tick="<<t.applied_tick
        <<" gps_lock_known="<<s.gps_lock_known<<" utc_valid="<<s.utc_valid<<std::endl;
}
}
int main(int argc,char**argv) {
 try {
    bool run=false,configure=false,mode_seen=false,time_seen=false,now=false,next=false;
    uint64_t target=0;unsigned seconds=0,wait_seconds=0,id=0;
    U230ReferenceConfig cfg;U230PpsSource time=U230PpsSource::Disabled;
    for(int i=1;i<argc;++i){std::string arg=argv[i];
        if(arg=="--help"){
            std::cout<<"Usage: u230_reference [--id N] [--observe-seconds N]\n"
                <<"  [--run --clock internal|gps_pps|external_pps|external_10mhz\n"
                <<"   --mode disabled|measure|auto|manual --time none|external|gps|internal --raw16 N]\n"
                <<"  [--wait-lock-seconds N] [--run --set-now TICK | --set-next-pps TICK]\n"
                <<"Default reads status only. Configuration requires idle/drained RX+TX.\n";
            return 0;
        }
        if(arg=="--run"){run=true;continue;}
        if(i+1>=argc)throw std::invalid_argument("missing option value");std::string v=argv[++i];
        if(arg=="--id")id=number(v,INT32_MAX);
        else if(arg=="--observe-seconds")seconds=number(v,3600);
        else if(arg=="--wait-lock-seconds")wait_seconds=number(v,3600);
        else if(arg=="--clock") {
            configure=true;
            if(v=="internal")cfg.clock_source=U230ClockSource::Internal;
            else if(v=="gps_pps")cfg.clock_source=U230ClockSource::GpsPps;
            else if(v=="external_pps")cfg.clock_source=U230ClockSource::ExternalPps;
            else if(v=="external_10mhz")cfg.clock_source=U230ClockSource::External10MHz;
            else throw std::invalid_argument("unknown clock source");
        } else if(arg=="--mode"){
            configure=true;mode_seen=true;
            if(v=="disabled")cfg.mode=U230ReferenceMode::Disabled;
            else if(v=="measure")cfg.mode=U230ReferenceMode::MeasureOnly;
            else if(v=="auto")cfg.mode=U230ReferenceMode::Automatic;
            else if(v=="manual")cfg.mode=U230ReferenceMode::Manual;
            else throw std::invalid_argument("unknown reference mode");
        } else if(arg=="--time") {
            configure=true;time_seen=true;
            if(v=="none")time=U230PpsSource::Disabled;
            else if(v=="external")time=U230PpsSource::External;
            else if(v=="gps")time=U230PpsSource::Gps;
            else if(v=="internal")time=U230PpsSource::Internal;
            else throw std::invalid_argument("unknown time source");
        } else if(arg=="--raw16"){cfg.raw16=number(v,65535);configure=true;}
        else if(arg=="--set-now"){now=true;target=number(v,UINT64_MAX);}
        else if(arg=="--set-next-pps"){next=true;target=number(v,UINT64_MAX);}
        else throw std::invalid_argument("unknown option: "+arg);
    }
    if((configure||now||next)&&!run)throw std::invalid_argument("mutations require --run");
    if(now&&next)throw std::invalid_argument("select one time load");
    U230ControlDevice d(id);
    std::cout<<"U230_REFERENCE build_id=0x"<<std::hex<<d.info().build_id<<std::dec<<std::endl;
    if(configure){
        if(!time_seen)time=d.getTimeSource();
        if(!mode_seen)cfg.mode=cfg.clock_source==U230ClockSource::Internal?U230ReferenceMode::Disabled:U230ReferenceMode::Automatic;
        std::cout<<"CONFIGURED generation="<<d.setSyncSource(cfg,time)<<std::endl;
    }
    if(wait_seconds)d.waitReferenceLocked(std::chrono::seconds(wait_seconds));
    if(now)d.setTimeNow(target);
    if(next){auto token=d.armTimeNextPps(target);d.waitTimeApplied(token,std::chrono::seconds(3));std::cout<<"PASS_TIME_APPLIED target="<<target<<" count="<<token.applied_count<<" epoch="<<token.epoch<<std::endl;}
    for(unsigned i=0;;++i){show(d);if(i==seconds)break;std::this_thread::sleep_for(std::chrono::seconds(1));}
    return 0;
 }catch(const std::exception&e){std::cerr<<"U230_REFERENCE_ERROR "<<e.what()<<std::endl;return 1;}
}
