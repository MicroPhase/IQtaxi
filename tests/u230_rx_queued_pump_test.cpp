#include "../src/driver/U230/u230_rx_dma_pump.hpp"
#include <deque>
#include <iostream>
using namespace sdr::driver::u230;
static void check(bool v, const char* s) { if (!v) throw std::runtime_error(s); }
static void check_stop_window()
{
    sdr::api::U230RxStreamOptions opts{};
    opts.packet_count=0;
    opts.channel_mask=1;
    opts.timed_start=true;
    opts.packets_per_dma=2;
    opts.sample_rate_hz=3840000;
    RxBatch batch(opts, AlignedRxConsumer{});
    // 16 slots, one held by the consumer. Every phase must drain a
    // full 16-packet FPGA queue and one final packet at STOP.
    check(batch.min_packets(15)==28, "3.84 MS/s aligned ring rejected");
    check(batch.min_packets(9)==16, "missing last packet space was counted");
    check(batch.min_packets(10)==18, "safe ring capacity underestimated");
    check(RxBatch(opts, {}).min_packets(15)==30, "fixed descriptor window changed");
    // RX32 needs >=33 packets in the remaining 15 descriptors. With 1R1T
    // and a four-packet cap, 15 PRB must use one descriptor per ms.
    opts.packets_per_dma=4;
    for (unsigned rate : {3840000u, 7680000u, 15360000u, 23040000u, 30720000u}) {
        opts.sample_rate_hz=rate;
        RxBatch aligned(opts, AlignedRxConsumer{});
        check(aligned.min_packets(15)==56, "unexpected RX32 aligned STOP budget");
        unsigned actual=0;
        for(unsigned i=0;i<15;++i)actual+=aligned.next();
        check(actual>=33 && actual<=60, "RX32 cannot drain or exceeds descriptor cap");
    }
    for (unsigned slots : {9u,10u,15u}) {
        auto seq=batch;
        unsigned worst=~0u, total=0;
        std::deque<unsigned> window;
        for (unsigned i=0; i<100; ++i) {
            window.push_back(seq.next());
            total+=window.back();
            if (window.size()>slots) {total-=window.front(); window.pop_front();}
            if (window.size()==slots) worst=std::min(worst,total);
        }
        check(worst==batch.min_packets(slots),"incorrect lower bound across descriptor phases");
    }
}
int main() { try {
 check_stop_window();
 for(unsigned mask: {1u,2u,3u}) {
 const uint64_t step=mask==3?510:1020;
    sdr::api::U230RxStreamOptions options;
    options.packet_count=mask==2?65540:131; options.packets_per_dma=16; options.queue_depth=4; options.channel_mask=mask;
    std::vector<std::vector<uint8_t>> memory(4, std::vector<uint8_t>(65536));
    std::deque<std::pair<unsigned,unsigned>> pending;
    std::vector<bool> occupied(4);
    unsigned submitted=0, emitted=0, consumed=0, calls=0;
    uint64_t first_tick=0x1ffffff00ull;
    bool started=false, short_dma=false, fail_consumer=false, corrupt_tick=false;
    auto map=[&](unsigned slot){ return memory.at(slot).data(); };
    auto submit=[&](unsigned slot,unsigned bytes){
        check(!occupied.at(slot),"reused an unconsumed slot");
        check(bytes && bytes<=65536,"bad tail size");
        occupied[slot]=true; pending.emplace_back(slot,bytes); ++submitted;
    };
    auto reap=[&]{
        check(started && !pending.empty(),"reap before ARM/no submitted request");
        auto entry=pending.front(); pending.pop_front(); ++calls;
        for(unsigned off=0;off<entry.second;off+=4096) {
            encode_iq_header(memory[entry.first].data()+off,false,{4096,0xa0,uint16_t(emitted),first_tick+step*emitted+(corrupt_tick && emitted==1 ? 1 : 0)});
            ++emitted;
        }
        return QueuedRxCompletion{entry.first,entry.second-(short_dma?16:0),0};
    };
    auto start=[&]{check(submitted==4,"ring not preposted before ARM");started=true;};
    auto consume=[&](const uint8_t* data,size_t bytes){
        if(fail_consumer)throw std::runtime_error("callback");
        auto slot=unsigned(std::find_if(memory.begin(),memory.end(),[&](const auto& p){return p.data()==data;})-memory.begin());
        check(occupied.at(slot),"not a ring mapping"); occupied[slot]=false; consumed+=bytes/4096;
    };
    auto report=run_rx_queued_pump(options,map,submit,reap,start,consume);
    check(report.packets==options.packet_count && report.dma_count==(options.packet_count+15)/16 && calls==report.dma_count && consumed==options.packet_count && pending.empty(),"tail/drain report");
    check(report.samples_per_channel==uint64_t(options.packet_count)*step && report.last_tick==0x1ffffff00ull+uint64_t(options.packet_count)*step-1,"dual timestamps");
    auto reset=[&]{pending.clear();std::fill(occupied.begin(),occupied.end(),false);submitted=emitted=consumed=calls=0;started=false;};
    reset(); options.timed_start=true; options.start_tick=first_tick;
    report=run_rx_queued_pump(options,map,submit,reap,start,consume);
    check(report.first_tick==options.start_tick,"scheduled first sample lost");
    reset(); ++options.start_tick;
    try { run_rx_queued_pump(options,map,submit,reap,start,consume); throw 42; }
    catch(const std::runtime_error&) {check(consumed==0 && calls==1,"wrong scheduled first sample delivered");}
    options.timed_start=false;
    reset();first_tick=UINT64_MAX-step+1;
    try { run_rx_queued_pump(options,map,submit,reap,start,consume); throw 42; }
    catch(const std::runtime_error&) {check(submitted==4 && calls==1 && consumed==0,"timestamp wrap delivered/reposted");}
    catch(const std::invalid_argument&) {check(submitted==4 && calls==1 && consumed==0,"timestamp wrap delivered/reposted");}
    first_tick=0x1ffffff00ull;
    reset();corrupt_tick=true;
    try { run_rx_queued_pump(options,map,submit,reap,start,consume); throw 42; }
    catch(const std::runtime_error&) {check(submitted==4 && calls==1,"corrupt timestamp delivered/reposted");}
    reset();corrupt_tick=false; short_dma=true;
    try { run_rx_queued_pump(options,map,submit,reap,start,consume); throw 42; }
    catch(const std::runtime_error&) {check(submitted==4 && calls==1,"short DMA retried/reposted");}
    reset();short_dma=false;fail_consumer=true;
    try { run_rx_queued_pump(options,map,submit,reap,start,consume); throw 42; }
    catch(const std::runtime_error&) {check(submitted==4 && calls==1,"callback failure reposted");}
    reset(); fail_consumer=false; options.packet_count=0;
    bool settled=false;
    auto reap_stop=[&] {
        if (calls==0) return reap();
        check(settled,"tail published before settlement");
        const auto slot=pending.front().first; pending.pop_front();
        if (++calls!=2) return QueuedRxCompletion{slot,0,-ECANCELED};
        encode_iq_header(memory[slot].data(),false,{4096,0xa0,uint16_t(emitted),first_tick+step*emitted});
        ++emitted;
        return QueuedRxCompletion{slot,4096,0};
    };
    report=run_rx_queued_pump(options,map,submit,reap_stop,start,consume,
        [&]{return consumed>=16;},[&]{check(!settled,"duplicate STOP");settled=true;});
    check(settled && report.packets==17 && report.dma_count==2 && submitted==4 && consumed==17 && pending.empty(),
          "STOP tail and unused requests were not settled in order");
    std::cout<<"PASS_RX_QUEUED_PUMP pre-ARM posting, direct-slot ownership, tail, seq/tick, short/callback faults\n";
    }
    return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;} }
