#include "../src/driver/U230/u230_rx_dma_pump.hpp"
#include <atomic>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace sdr::driver::u230;
using sdr::api::U230RxStreamOptions;
void check(bool value,const char* text){if(!value)throw std::runtime_error(text);}
template<class F>void rejects(F f){bool failed=false;try{f();}catch(const std::exception&){failed=true;}check(failed,"expected rejection");}
struct FakeDMA {
    std::vector<uint8_t> memory = std::vector<uint8_t>(1024*1024);
    unsigned calls=0, next_packet=0, channels=1;
    uint64_t first_tick=10000;
    bool started=false, fail_second=false, corrupt_tick=false;
    int dma(unsigned bytes) {
        check(started,"DMA before ARM");++calls;
        if(fail_second && calls==2)return -1;
        for(unsigned offset=0;offset<bytes;offset+=4096){
            encode_iq_header(memory.data()+offset,false,{4096,0xa0,uint16_t(next_packet),first_tick+next_packet*(1020/channels)+(corrupt_tick && next_packet==1 ? 1 : 0)});
            for(unsigned n=16;n<4096;n+=4)iq_store_le(memory.data()+offset+n,next_packet,4);
            ++next_packet;
        }
        // Model a hardware transfer; let the consumer run between completions.
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        return int(bytes);
    }
};
int main(){try{
    U230RxStreamOptions options;options.packet_count=200;options.packets_per_dma=16;options.queue_depth=8;
    FakeDMA fake;uint64_t delivered=0;
    auto report=run_rx_dma_pump(options,fake.memory.data(),[&](unsigned bytes){return fake.dma(bytes);},[&]{fake.started=true;},
        [&](const uint8_t* data,size_t bytes){for(size_t off=0;off<bytes;off+=4096){check(iq_load_le(data+off+16,4)==delivered,"mapped buffer overwritten before consumption");++delivered;}});
    check(delivered==200 && report.packets==200 && report.dma_count==13 && report.samples_per_channel==204000,"RX0 report/tail DMA");
    check(report.first_tick==10000 && report.last_tick==213999 && report.bytes==819200,"RX0 timestamps");
    options.channel_mask=3;fake=FakeDMA{};fake.channels=2;
    report=run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},{});
    check(report.samples_per_channel==102000 && report.last_tick==111999,"dual tick accounting");
    options.channel_mask=2;fake=FakeDMA{};
    report=run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},{});
    check(report.samples_per_channel==204000 && report.last_tick==213999,"RX2 single tick accounting");
    options.timed_start=true; options.start_tick=10000;fake=FakeDMA{};
    report=run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},{});
    check(report.first_tick==options.start_tick,"scheduled legacy pump tick");
    ++options.start_tick;fake=FakeDMA{};
    rejects([&]{run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},{});});
    options.timed_start=false;
    options.channel_mask=0x10002;unsigned touched=0;
    rejects([&]{run_rx_dma_pump(options,fake.memory.data(),[&](unsigned){++touched;return 0;},[&]{++touched;},{});});
    check(!touched,"invalid configuration touched hardware");
    options.channel_mask=1;fake=FakeDMA{};fake.fail_second=true;
    rejects([&]{run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},{});});
    check(fake.calls==2,"failed DMA was retried or mapping reused");
    fake=FakeDMA{};fake.first_tick=UINT64_MAX-1019;
    rejects([&]{run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},{});});
    fake=FakeDMA{};fake.corrupt_tick=true;
    rejects([&]{run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},{});});
    fake=FakeDMA{};
    rejects([&]{run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},
        [&](const uint8_t*,size_t){throw std::runtime_error("consumer failure");});});
    fake=FakeDMA{};options.queue_depth=2;
    rejects([&]{run_rx_dma_pump(options,fake.memory.data(),[&](unsigned n){return fake.dma(n);},[&]{fake.started=true;},
        [&](const uint8_t*,size_t){std::this_thread::sleep_for(std::chrono::milliseconds(10));});});
    std::cout<<"PASS_RX_DMA_PUMP continuous seq/tick, dual, tail, slot ownership, invalid args, DMA/callback/queue faults\n";
    return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
