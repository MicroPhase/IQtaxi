#include "sdr/api/U230ControlDevice.hpp"
#include "../../driver/U230/u230_iq_protocol.hpp"
#include "../../driver/M300/m300_xdma_protocol.hpp"
#include <algorithm>
#include <chrono>
#include <thread>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <string>

int main(int argc,char** argv) {
 try {
    uint32_t samples=16320,packet_bytes=4096,repeat=1,rate=61440000;bool init=true,run=false,prbs=false;
    std::string output;bool set_time=false;uint64_t requested_tick=0;
    auto number=[](const char* t){size_t n;const std::string s(t);auto v=std::stoull(s,&n,0);
        if(n!=s.size() || v>UINT32_MAX)throw std::invalid_argument("invalid number");return uint32_t(v);};
    for(int i=1;i<argc;++i) {
        std::string a=argv[i];
        if(a=="--help") {std::cout<<"Usage: u230_rx_capture --run [--skip-init] [--prbs] [--set-time TICK] [--samples N] [--packet-bytes N] [--rate Hz] [--repeat N] [--output FILE]\n"
            <<"RX0 bounded capture, AD9361 stays 2R2T. Default runs full init + PN before capture.\n";return 0;}
        if(a=="--run")run=true;
        else if(a=="--skip-init")init=false;
        else if(a=="--prbs")prbs=true;
        else if(a=="--set-time" && i+1<argc){std::string t=argv[++i];size_t n;requested_tick=std::stoull(t,&n,0);if(n!=t.size())throw std::invalid_argument("invalid tick");set_time=true;}
        else if(a=="--samples" && i+1<argc)samples=number(argv[++i]);
        else if(a=="--packet-bytes" && i+1<argc)packet_bytes=number(argv[++i]);
        else if(a=="--repeat" && i+1<argc)repeat=number(argv[++i]);
        else if(a=="--rate" && i+1<argc)rate=number(argv[++i]);
        else if(a=="--output" && i+1<argc)output=argv[++i];
        else throw std::invalid_argument("unknown argument: "+a);
    }
    if(!run || repeat<1 || repeat>1000)throw std::invalid_argument("--run required, repeat 1..1000");
    sdr::api::U230ControlDevice device;
    std::cout<<std::unitbuf<<"U230 bounded RX0 BUILD_ID="<<std::hex<<device.info().build_id<<std::dec<<"\n";
    if(init){sdr::api::U230Ad9361Options o;o.sample_rate_hz=rate;o.pn_observation_ms=1000;
        const auto r=device.initializeAd9361(o);
        std::cout<<"PASS init/PN 2R2T RX="<<r.sample_rate_hz<<" TX="<<r.tx_sample_rate_hz<<"\n";}
    if(set_time){
        device.writeAxi32(0x44a20030,uint32_t(requested_tick));
        device.writeAxi32(0x44a20034,uint32_t(requested_tick>>32));
        const auto expected=device.readAxi32(0x44a20040)+1;
        device.writeAxi32(0x44a2003c,5);
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
        while(device.readAxi32(0x44a20044)!=expected){
            if(std::chrono::steady_clock::now()>deadline)throw std::runtime_error("SET_TIME pending; command not cancelled");
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const uint64_t tick=uint64_t(device.readAxi32(0x44a20050))|(uint64_t(device.readAxi32(0x44a20054))<<32);
        if(device.readAxi32(0x44a20048) || tick!=requested_tick)throw std::runtime_error("SET_TIME result mismatch");
        std::cout<<"PASS_SET_TIME tick="<<tick<<" epoch="<<device.readAxi32(0x44a2004c)<<"\n";
    }
    // Restore the exact pre-test registers, including on verification failures.
    struct Restore {
        sdr::api::U230ControlDevice& d;bool active=false;uint8_t bist=0;uint32_t ctrl[4]{};
        void restore(){if(!active)return;d.writeSpi8(0x3f4,bist);for(unsigned c=0;c<4;++c)d.writeAxi32(0x44a00400+c*0x40,ctrl[c]);active=false;}
        ~Restore(){if(active)try{restore();}catch(const std::exception& e){std::cerr<<"RESTORE_FAILED "<<e.what()<<"\n";}}
    } restore{device};
    if(prbs){restore.bist=device.readSpi8(0x3f4);
        for(unsigned c=0;c<4;++c)restore.ctrl[c]=device.readAxi32(0x44a00400+c*0x40);
        restore.active=true;
        for(unsigned c=0;c<4;++c)device.writeAxi32(0x44a00400+c*0x40,0x51); // signed12, bypass DC/IQ correction
        device.writeSpi8(0x3f4,9); // no-OS BIST_INJ_RX: BIST_CTRL_POINT(2)|BIST_ENABLE
        std::cout<<"source=AD9361_RX_BIST_PRBS (digital LVDS/host test, RF bypassed)\n";
    } else std::cout<<"source=AD9361_RF_ADC (uncontrolled input, content not a known sequence)\n";
    uint64_t previous_last=0;
    for(uint32_t round=0;round<repeat;++round){
        const auto bytes=device.captureRx0(samples,packet_bytes,rate);
        // Preserve raw DMA bytes even if the following content checks fail.
        if(!output.empty() && round==0){std::ofstream f(output,std::ios::binary);f.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());if(!f)throw std::runtime_error("write capture");}
        size_t offset=0,count=0,packets=0;uint64_t first=0;
        bool have_pn=false;uint16_t previous_pn=0;size_t pn_checked=0;
        int min_i=32767,max_i=-32768,min_q=32767,max_q=-32768;std::set<uint32_t> distinct;
        while(offset<bytes.size()){
            using namespace sdr::driver::u230;
            const auto h=decode_iq_header(bytes.data()+offset,bytes.size()-offset,false);
            const auto oracle=sdr::driver::parse_header(bytes.data()+offset);
            if(h.length>bytes.size()-offset || h.seq!=uint16_t(packets) ||
               oracle.length!=h.length || oracle.magic_type!=0x5503 || oracle.sid!=h.sid || oracle.seq!=h.seq)
                throw std::runtime_error("IQTAXI header/length/sequence mismatch");
            if(packets==0)first=h.timestamp;
            if(h.timestamp!=first+count)throw std::runtime_error("sample timestamp discontinuity");
            for(size_t b=16;b<h.length;b+=4){int16_t i,q;decode_sc16(bytes.data()+offset+b,false,i,q);
                min_i=std::min(min_i,int(i));max_i=std::max(max_i,int(i));min_q=std::min(min_q,int(q));max_q=std::max(max_q,int(q));
                if(prbs){
                    const uint16_t ri=uint16_t(i)&0xfff,rq=uint16_t(q)&0xfff;
                    uint16_t reverse=0;for(unsigned bit=0;bit<12;++bit)reverse|=((rq>>bit)&1)<<(11-bit);
                    if((ri&0xff)!=(reverse>>4))throw std::runtime_error("BIST I/Q relation failed at sample "+std::to_string(count));
                    const uint16_t pn=uint16_t((ri<<4)|(reverse&15));
                    if(have_pn){unsigned parity=0;for(unsigned bit=0;bit<16;++bit)if((0xfff6u>>bit)&1)parity^=(previous_pn>>bit)&1;
                        if(pn!=uint16_t((previous_pn<<1)|parity))throw std::runtime_error("BIST sequence discontinuity at sample "+std::to_string(count));
                        ++pn_checked;
                    }
                    if(pn==0)throw std::runtime_error("BIST zero state");previous_pn=pn;have_pn=true;
                }
                distinct.insert(uint32_t(iq_load_le(bytes.data()+offset+b,4)));++count;}
            offset+=h.length;++packets;
        }
        if(count!=samples || (set_time && first<requested_tick) || (round && first<=previous_last))throw std::runtime_error("sample count or free-running time mismatch");
        previous_last=first+count-1;
        std::cout<<"PASS_RX0 round="<<round+1<<" bytes="<<bytes.size()<<" packets="<<packets<<" samples="<<count
            <<" first_tick="<<first<<" last_tick="<<previous_last<<" distinct="<<distinct.size()
            <<" pn_transitions="<<pn_checked<<" I=["<<min_i<<","<<max_i<<"] Q=["<<min_q<<","<<max_q<<"]\n";
    }
    restore.restore();
    return 0;
 }catch(const std::exception& e){std::cerr<<"FAIL_RX0 "<<e.what()<<"\n";return 1;}
}
