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
void capabilities() {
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
