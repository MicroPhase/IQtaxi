// Supported finite scope only. No fake STOP/cancel implementation: the current
// ABI cannot prove those lifecycle operations. External DMA boundaries below
// inject deterministic completions/timeouts into the real production pumps.
#include "../src/driver/U230/u230_stream_capabilities.hpp"
#include "../src/driver/U230/u230_rx_dma_pump.hpp"
#include "../src/driver/U230/u230_tx_dma_pump.hpp"
#include <array>
#include <atomic>
#include <condition_variable>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <vector>
using namespace sdr;
namespace u = sdr::driver::u230;
namespace {
void check(bool value,const char* text) { if(!value) throw std::runtime_error(text); }
template<class E=std::exception,class F> void fails(F f) {
    try { f(); } catch(const E&) { return; }
    throw std::runtime_error("expected failure was not reported");
}
void r1_rates() {
    for (uint32_t rate=2084000;rate<=122880000;rate+=1000) {
        const auto packets=u::r1_rx_batch(rate);
        check(packets<=128 && uint64_t(packets)*1020*1000>=rate, "R1 DMA window");
        auto p=u::r1_clock_plan(rate);
        const unsigned scale=p.bypass ? 2 : 1;
        check(p.bypass==(rate>61440000) && p.rx.back()*scale==rate && p.tx.back()*scale==rate,
              "R1 effective rate");
        check(p.rx[0]==p.tx[0] && p.rx[0]>=715000000 && p.rx[0]<=1430000000 &&
              (!p.bypass || p.rx[0]==2*p.rx[1] || p.rx[0]==4*p.rx[1]),"BBPLL range/divider");
        check((p.rx[1]==2*p.tx[1] || p.rx[1]==p.tx[1]) && p.rx[1]>=25000000 &&
              p.rx[1]<=640000000 && p.tx[1]<=320000000,"R1 converter clocks");
        const auto div=p.rx[0]/p.rx[1];
        check(div>=2 && div<=64 && !(div&(div-1)) && p.rx[1]*div==p.rx[0],"ADC divider");
        const auto check_filter = [rate](uint8_t filter,uint32_t converter) {
            check((filter&0xc3)==0x40 && converter==rate*(1+((filter>>4)&3))*
                  (1+((filter>>3)&1))*(1+((filter>>2)&1)),"R1 filter byte disagrees with output rate");
        };
        check_filter(p.rx_filter,p.rx[1]);
        check_filter(p.tx_filter,p.tx[1]);
        check(p.rx[3]*scale==2*rate,"R1 DATA_CLK mismatch");
    }
    for (auto rate : {2083000u,30720001u,61440001u,122881000u})
        fails<std::invalid_argument>([&]{ u::r1_clock_plan(rate); });
    u::validate_tx_grid(3,61440000,1); // regular two-channel image
    u::validate_tx_grid(3,30720000,1);
    for (auto rate : {2084000u,3840000u,30720000u,61440000u,76800000u,100000000u,122880000u}) {
        u::validate_tx_grid(1,rate,2,true);
        fails<std::invalid_argument>([&]{ u::validate_tx_grid(1,rate,1,true); });
        fails<std::invalid_argument>([&]{ u::validate_tx_grid(3,rate,2,true); });
    }
}
void capabilities() {
    r1_rates();
    const auto dual = u::decode_stream_capabilities(2,0x2fe03,2,0x17f);
    const auto single = u::decode_stream_capabilities(2,0x3ee03,2,0x76f);
    check(dual.unified() && dual.paired_mask2 && !dual.r1_rx() &&
          dual.sampleRateRange().maximum==61440000, "unified dual format");
    check(single.unified() && single.r1_duplex() && !single.paired_mask2 &&
          single.sampleRateRange().maximum==122880000, "unified single format");
    for (auto bad : {u::decode_stream_capabilities(2,0x2fe03,2,0x76f),
                     u::decode_stream_capabilities(2,0x3ee03,2,0x17f),
                     u::decode_stream_capabilities(2,0x1ee03,2,0x76f),
                     u::decode_stream_capabilities(2,0x2fe03,1,0x17f)})
        check(!bad.unified(),"mismatched or legacy image cannot switch");
    const auto rx_only=u::decode_stream_capabilities(2,0x1ee03,0,0);
    const auto range=rx_only.sampleRateRange();
    check(range.minimum==2084000 && range.maximum==122880000 && range.step==1000,
          "R1 RX rate grid");
    check(rx_only.r1_rx_only() && !rx_only.tx_source_stop,"original R1 admits TX");
    for (auto features : {0x36fu,0x3efu}) {
        const auto r1=u::decode_stream_capabilities(2,0x1ee03,2,features);
        check(r1.sampleRateRange().maximum==122880000,"R1 duplex rate range");
        check(r1.r1_duplex() && r1.tx_source_stop && r1.timed_tx && !r1.paired_mask2,"R1 duplex negotiation");
    }
    for (auto mismatch : {u::decode_stream_capabilities(2,0x1ee03,2,0x16f),
                          u::decode_stream_capabilities(2,0x1ee03,2,0x37f),
                          u::decode_stream_capabilities(2,0x1ee03,1,0x36f),
                          u::decode_stream_capabilities(2,0x3e03,2,0x36f)}) {
        fails<std::runtime_error>([&]{ mismatch.sampleRateRange(); });
        check(!mismatch.r1_duplex() && !mismatch.finite_tx && !mismatch.tx_source_stop,
              "mismatched R1 banks admitted TX");
    }
    const auto c=u::decode_stream_capabilities(2,0x3e03,2,0x1f);
    check(c.finite_rx && c.finite_tx && c.timed_rx && c.timed_tx && c.paired_mask2,"finite capability decode");
    check(c.rx_source_unbounded && c.rx_source_stop && !c.tx_source_stop,"source contract");
    check(u::decode_stream_capabilities(2,0x3e03,2,0xff).tx_source_stop,
          "ordered TX STOP feature not exposed");
    check(!u::decode_stream_capabilities(2,0x3e03,1,0xff).tx_source_stop &&
          !u::decode_stream_capabilities(2,0x3e03,2,0x47).tx_source_stop,
          "ordered TX STOP enabled without matching version and ABORT capability");
    check(!c.dma_cancel && !c.bounded_stop && !c.continuous_rx && !c.continuous_tx &&
          !c.generic_streamers && !c.arbitrary_tail,"unsafe lifecycle enabled");
    for(auto rv:{0u,1u,3u,UINT32_MAX}) {
        auto bad=u::decode_stream_capabilities(rv,UINT32_MAX,99,UINT32_MAX);
        check(!bad.finite_rx && !bad.finite_tx && !bad.timed_rx && !bad.timed_tx &&
              !bad.rx_source_unbounded && !bad.rx_source_stop && !bad.paired_mask2,
              "unknown hardware guessed compatible");
    }
    auto absent=u::decode_stream_capabilities(2,0,2,0);
    check(!absent.finite_rx && !absent.finite_tx && !absent.timed_rx && !absent.timed_tx &&
          !absent.rx_source_unbounded && !absent.rx_source_stop && !absent.paired_mask2,
          "absent features enabled");
    check(!u::decode_stream_capabilities(2,0x603,1,7).timed_rx,"timed RX inferred without bit");
    check(!u::decode_stream_capabilities(2,0x3e03,2,7).paired_mask2,"one-sided mask2 enabled");
}
void peer_modes() {
    for(auto mask:{1u,2u,3u}) {
        u::validate_peer_mode(mask,61440000,true,mask,61440000);
        fails<std::invalid_argument>([&]{u::validate_peer_mode(mask,30720000,true,mask,61440000);});
        fails<std::invalid_argument>([&]{u::validate_peer_mode(mask,61440000,true,mask==3?1:3,61440000);});
    }
    api::U230RxStreamOptions r;r.packet_count=0;
    fails<std::invalid_argument>([&]{u::validate_rx_stream_options(r);});
}
void rx_faults(unsigned mask) {
    api::U230RxStreamOptions o;o.channel_mask=mask;o.packet_count=8;o.packets_per_dma=1;o.queue_depth=2;
    std::array<std::vector<uint8_t>,2> memory{std::vector<uint8_t>(4096),std::vector<uint8_t>(4096)};
    std::array<bool,2> owned{};unsigned posted=0,consumed=0,reaped=0;
    const auto before=memory;
    fails<std::system_error>([&]{u::run_rx_queued_pump(o,
        [&](unsigned s){return memory[s].data();},
        [&](unsigned s,unsigned){check(!owned[s],"RX reused DMA-owned slot");owned[s]=true;++posted;},
        [&]() -> u::QueuedRxCompletion { ++reaped;throw std::system_error(ETIMEDOUT,std::generic_category()); },
        []{},[&](const uint8_t*,size_t){++consumed;});});
    check(posted==2 && reaped==1 && !consumed && owned[0] && owned[1] && memory==before,
          "RX timeout retried, delivered or released uncertain memory");
    for(int error:{0,-5}) {
        posted=consumed=reaped=0;owned={};
        fails<std::runtime_error>([&]{u::run_rx_queued_pump(o,
            [&](unsigned s){return memory[s].data();},
            [&](unsigned s,unsigned){owned[s]=true;++posted;},
            [&]{++reaped;return u::QueuedRxCompletion{0,16,error};},[] {},
            [&](const uint8_t*,size_t){++consumed;});});
        check(posted==2 && reaped==1 && !consumed,"RX bad completion reposted");
    }
}
void rx_backpressure(unsigned mask) {
    api::U230RxStreamOptions o;o.channel_mask=mask;o.packet_count=4;o.packets_per_dma=1;o.queue_depth=2;
    std::array<std::vector<uint8_t>,2> memory{std::vector<uint8_t>(4096),std::vector<uint8_t>(4096)};
    std::atomic<unsigned> posted{0};std::mutex mutex;std::condition_variable cv;
    bool entered=false,released=false;
    auto worker=std::async(std::launch::async,[&]{
        fails<std::runtime_error>([&]{u::run_rx_queued_pump(o,
            [&](unsigned s){return memory[s].data();},[&](unsigned,unsigned){++posted;},
            [&]{u::encode_iq_header(memory[0].data(),false,{4096,0xa0,0,1000});return u::QueuedRxCompletion{0,4096,0};},[] {},
            [&](const uint8_t*,size_t){
                std::unique_lock<std::mutex> lock(mutex);entered=true;cv.notify_all();
                cv.wait(lock,[&]{return released;});
                throw std::runtime_error("consumer failure after backpressure");
            });});
    });
    bool observed;
    {std::unique_lock<std::mutex> lock(mutex);
        observed=cv.wait_for(lock,std::chrono::seconds(2),[&]{return entered;});}
    const auto during=posted.load();
    {std::lock_guard<std::mutex> lock(mutex);released=true;}cv.notify_all();
    worker.get();
    check(observed && during==2 && posted==2,"callback-owned slot reposted while blocked/failed");
}
void tx_faults(unsigned mask) {
    api::U230TxStreamOptions o;o.channel_mask=mask;o.packet_count=8;o.packets_per_dma=1;o.queue_depth=2;
    std::array<std::vector<uint8_t>,2> memory{std::vector<uint8_t>(4096),std::vector<uint8_t>(4096)};
    for(bool timeout:{true,false}) {
        unsigned produced=0,posted=0,reaped=0;std::array<bool,2> owned{};
        fails<std::runtime_error>([&]{u::run_tx_queued_pump(o,1000,
            [&](unsigned s){return memory[s].data();},
            [&](unsigned s,unsigned){check(!owned[s],"TX reused DMA-owned slot");owned[s]=true;++posted;},
            [&]() -> u::QueuedTxCompletion {
                ++reaped;
                if(timeout)throw std::system_error(ETIMEDOUT,std::generic_category());
                return {0,16,-5};
            },[] {},[] {},[&](uint8_t*,size_t,uint64_t){++produced;});});
        check(produced==2 && posted==1 && reaped==1 && owned[0],"TX fault refilled or retried uncertain slot");
    }
    unsigned posted=0;
    fails<std::invalid_argument>([&]{o.packet_count=0;u::run_tx_queued_pump(o,1000,
        [&](unsigned s){return memory[s].data();},[&](unsigned,unsigned){++posted;},
        []{return u::QueuedTxCompletion{0,4096,0};},[] {},[] {},[](uint8_t*,size_t,uint64_t){});});
    check(!posted,"zero count emulated open-ended TX");
}
}
int main() {try {
    capabilities();peer_modes();
    for(auto mask:{1u,2u,3u}){rx_faults(mask);rx_backpressure(mask);tx_faults(mask);}
    std::cout<<"PASS_FINITE_LIFECYCLE mask1/2/3 peer modes, timeout/short/error retention, callback backpressure; open-ended lifecycle CLOSED\n";
    return 0;
} catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
