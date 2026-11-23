#include "sdr/api/U230ControlDevice.hpp"
#include "../../driver/U230/u230_iq_protocol.hpp"
#include "../../driver/U230/u230_channel_mode.hpp"
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <future>
#include <iostream>
#include <thread>
#include <vector>

namespace {
constexpr unsigned period = 2047;
constexpr uint32_t rx_status = 0x44a20008;
constexpr uint32_t isolation_prefix_packets = 4096;
constexpr uint32_t isolation_reopen_packets = 2048;
constexpr uint32_t isolation_build = 0x20522036;
constexpr uint32_t recovery_build = 0x20522038;
constexpr uint32_t buffered_tx_build = 0x20522039;
constexpr uint32_t mode_diagnostics = 0x44a200a0;
uint32_t number(const char* text,uint32_t minimum,uint32_t maximum) {
    const auto value=std::stoull(text);
    if(value<minimum || value>maximum)throw std::invalid_argument("test option out of range");
    return uint32_t(value);
}
uint16_t code(uint64_t n) { return uint16_t(n%period+1); }
struct Restore {
    sdr::api::U230ControlDevice& device;
    uint8_t loop, bist;
    uint32_t adc[4], source[4], correction[4];
    explicit Restore(sdr::api::U230ControlDevice& d) : device(d) {
        loop=d.readSpi8(0x3f5);bist=d.readSpi8(0x3f4);
        for(unsigned c=0;c<4;++c) {
            adc[c]=d.readAxi32(0x44a00400+c*0x40);
            source[c]=d.readAxi32(0x44a04418+c*0x40);
            correction[c]=d.readAxi32(0x44a04414+c*0x40);
        }
    }
    ~Restore() {
        try {
            device.writeSpi8(0x3f5,loop);device.writeSpi8(0x3f4,bist);
            for(unsigned c=0;c<4;++c) {
                device.writeAxi32(0x44a00400+c*0x40,adc[c]);
                device.writeAxi32(0x44a04418+c*0x40,source[c]);
                device.writeAxi32(0x44a04414+c*0x40,correction[c]);
            }
            device.writeAxi32(0x44a04044,1);
        } catch(const std::exception& e) { std::cerr<<"RESTORE_FAILED "<<e.what()<<'\n'; }
    }
};
}
int main(int argc,char** argv) {
    try {
        bool run=false, initialize=true, duplex=true, queued=true, timed_rx=false;
        bool rx_stop_isolation=false, tx_stop=false, tx_fault_recovery=false, peer_reopen=false;
        bool tx_drain=false;
        std::string duplex_stop;
        uint32_t queue_depth=8,packets_per_dma=256,producer_stall_us=0,stall_after_packets=4096;
        uint32_t count=4096,mask=3;
        for(int i=1;i<argc;++i) {
            const std::string arg=argv[i];
            if(arg=="--help") {
                std::cout<<"u230_tx_duplex --run [--mask 1|2|3] [--tx-only] [--skip-init] [--packets N] [--sync-tx] [--timed-rx]\n"
                    "  --rx-stop-isolation: stop and reopen RX during one finite TX; requires --packets N >= 16384.\n"
                    "  --tx-stop: empty, future and running packet STOP with continuous loopback RX.\n"
                    "  --tx-drain: verify exact packet playback including the final short DMA batch.\n"
                    "  --duplex-stop rx-first|tx-first|both: verify two open-ended directions and reopen.\n"
                    "  --tx-fault-recovery: inject ordered TX starvation before the dual STOP test.\n"
                    "  --peer-reopen: in rx-first or tx-first, reopen the stopped direction while its peer stays active.\n"
                    "Physical paired RX1/TX1, RX2/TX2 or both; scheduled sample ticks.\n";return 0;
            }
            if(arg=="--run")run=true;
            else if(arg=="--mask" && i+1<argc)mask=number(argv[++i],1,3);
            else if(arg=="--skip-init")initialize=false;
            else if(arg=="--tx-only")duplex=false;
            else if(arg=="--sync-tx")queued=false;
            else if(arg=="--timed-rx")timed_rx=true;
            else if(arg=="--rx-stop-isolation")rx_stop_isolation=true;
            else if(arg=="--tx-stop")tx_stop=true;
            else if(arg=="--tx-drain")tx_drain=true;
            else if(arg=="--tx-fault-recovery")tx_fault_recovery=true;
            else if(arg=="--peer-reopen")peer_reopen=true;
            else if(arg=="--duplex-stop" && i+1<argc) {
                duplex_stop=argv[++i];
                if(duplex_stop!="rx-first" && duplex_stop!="tx-first" && duplex_stop!="both")
                    throw std::invalid_argument("--duplex-stop requires rx-first, tx-first, or both");
            }
            else if(arg=="--producer-stall-us" && i+1<argc)producer_stall_us=number(argv[++i],1,1000000);
            else if(arg=="--stall-after-packets" && i+1<argc)stall_after_packets=number(argv[++i],0,UINT32_MAX);
            else if(arg=="--queue-depth" && i+1<argc)queue_depth=number(argv[++i],2,16);
            else if(arg=="--dma-packets" && i+1<argc)packets_per_dma=number(argv[++i],1,1024);
            else if(arg=="--packets" && i+1<argc) {
                auto v=std::stoull(argv[++i]);
                if(!v || v>UINT32_MAX-60000)throw std::invalid_argument("packet count out of range");
                count=uint32_t(v);
            } else throw std::invalid_argument("usage: u230_tx_duplex --run [--skip-init] [--tx-only] [--packets N] [--sync-tx] [--queue-depth 2..16] [--dma-packets 1..1024] [--producer-stall-us N --stall-after-packets N]");
        }
        if(!run)throw std::invalid_argument("--run required");
        if(rx_stop_isolation && (!duplex || !queued || producer_stall_us || count<16384))
            throw std::invalid_argument("--rx-stop-isolation requires queued duplex, no artificial stall, and --packets >= 16384");
        if (tx_stop && (!queued || !duplex || rx_stop_isolation || producer_stall_us || count<1024))
            throw std::invalid_argument("--tx-stop requires queued duplex and at least 1024 packets");
        if(!duplex_stop.empty() && (!queued || !duplex || rx_stop_isolation || tx_stop || producer_stall_us || count<1024 || count>16384))
            throw std::invalid_argument("--duplex-stop requires queued duplex without conflicting modes and --packets 1024..16384");
        if(tx_fault_recovery && (duplex_stop.empty() || packets_per_dma<32))
            throw std::invalid_argument("--tx-fault-recovery requires --duplex-stop and at least 32 packets per DMA");
        if(peer_reopen && (tx_fault_recovery || (duplex_stop!="rx-first" && duplex_stop!="tx-first")))
            throw std::invalid_argument("--peer-reopen requires --duplex-stop rx-first or tx-first, without fault injection");
        if (tx_drain && (!duplex || !queued || rx_stop_isolation || tx_stop ||
                         !duplex_stop.empty() || producer_stall_us))
            throw std::invalid_argument("--tx-drain requires queued duplex without conflicting modes");
        timed_rx=timed_rx || rx_stop_isolation || tx_stop || tx_drain;
        if(timed_rx && !duplex)throw std::invalid_argument("--timed-rx requires duplex mode");
        sdr::api::U230ControlDevice device;
        if (tx_stop && !(device.readAxi32(0x44a20104)&0x40)) {
            sdr::api::U230TxStreamOptions probe;
            probe.packet_count=0;
            (void)device.transmitTxUntilStopped(probe,[]{return true;},std::chrono::seconds(1),
                [](uint8_t*,size_t,uint64_t){throw std::logic_error("unexpected producer call");});
            throw std::runtime_error("old bit incorrectly accepted ordered TX STOP");
        }
        if(rx_stop_isolation && device.info().build_id!=isolation_build)
            throw std::runtime_error("RX STOP isolation test requires qualified BUILD_ID=20522036");
        if (!duplex_stop.empty()) {
            const auto caps = device.getStreamCapabilities();
            if (!caps.rx_source_stop || !caps.timed_rx || !caps.tx_source_stop ||
                (mask == 2 && !caps.paired_mask2)) {
                throw std::runtime_error("dual open-ended test requires timed RX, RX STOP, ordered TX STOP and the selected mask");
            }
        }
        if(tx_fault_recovery && device.info().build_id!=recovery_build &&
           device.info().build_id!=buffered_tx_build)
            throw std::runtime_error("fault recovery test requires BUILD_ID=20522038 or 20522039");
        std::cout<<std::unitbuf<<"TX_DUPLEX BUILD_ID="<<std::hex<<device.info().build_id<<std::dec<<" mask="<<mask<<" physical_pair="<<(mask==3?"RX1+RX2/TX1+TX2":mask==2?"RX2/TX2":"RX1/TX1")<<'\n';
        if(initialize) {
            auto init=device.initializeAd9361();
            std::cout<<"PASS_INIT_PN rx="<<init.sample_rate_hz<<" tx="<<init.tx_sample_rate_hz<<'\n';
        }
        Restore restore(device);
        device.writeSpi8(0x3f4,0);
        device.writeSpi8(0x3f5,(restore.loop&~0x80)|1); // AD9361 internal TX->RX loopback.
        for(unsigned c=0;c<4;++c) {
            device.writeAxi32(0x44a00400+c*0x40,0x51); // Signed 12-bit RX, no IQ correction.
            device.writeAxi32(0x44a04414+c*0x40,0);
            device.writeAxi32(0x44a04418+c*0x40,2); // External DMA user source.
        }
        device.writeAxi32(0x44a04044,1);
        // Precomputed periodic payload: callback uses memcpy, no allocation or
        // sample arithmetic inside the time-critical gap between H2C requests.
        const unsigned channels=sdr::driver::u230::channel_count(mask),stride=channels*4;
        const uint64_t packet_ticks=sdr::driver::u230::ticks_per_packet(mask);
        std::vector<uint8_t> pattern(period*stride);
        for(unsigned n=0;n<period;++n) {
            for(unsigned lane=0;lane<channels;++lane) {
                const unsigned physical=sdr::driver::u230::physical_channel(mask,lane);
                const auto value=uint16_t(code(n)^(physical ? 0x555 : 0));
                sdr::driver::u230::encode_sc16(pattern.data()+n*stride+lane*4,true,
                    int16_t(value<<4),int16_t((4095-value)<<4));
            }
        }
        bool producer_stalled=false;
        if(producer_stall_us)std::cout<<"TX_STIMULUS producer_stall_us="<<producer_stall_us
            <<" after_packets="<<stall_after_packets<<'\n';
        auto producer=[&](uint8_t* out,size_t bytes,uint64_t first) {
            if(producer_stall_us && !producer_stalled && first/packet_ticks>=stall_after_packets) {
                producer_stalled=true;
                std::this_thread::sleep_for(std::chrono::microseconds(producer_stall_us));
            }
            size_t pos=(first%period)*stride;
            while(bytes) {
                const size_t chunk=std::min(bytes,pattern.size()-pos);
                std::memcpy(out,pattern.data()+pos,chunk);
                out+=chunk;bytes-=chunk;pos=0;
            }
        };
        sdr::api::U230RxStreamOptions rx;
        rx.channel_mask=mask;rx.packet_count=rx_stop_isolation ? 0 : count+60000;
        sdr::api::U230TxStreamOptions tx;
        tx.use_queued_dma=queued;tx.queue_depth=queue_depth;tx.packets_per_dma=packets_per_dma;
        tx.packet_count=(tx_stop || tx_drain) ? 0 : count;tx.channel_mask=mask;
        if (tx_stop) {
            const auto stop_timeout=std::chrono::seconds(2);
            const auto empty=device.transmitTxUntilStopped(tx,[]{return true;},stop_timeout,
                [](uint8_t*,size_t,uint64_t){throw std::logic_error("empty STOP called producer");});
            if (empty.packets || empty.dma_count || empty.samples_per_channel || empty.first_tick || empty.last_tick)
                throw std::runtime_error("empty TX STOP reported nonzero playback");
            for (int attempt=0;attempt<2;++attempt) {
                bool stopped=false;
                uint64_t preload=0;
                const auto future=device.transmitTxUntilStopped(tx,[&]{return stopped;},stop_timeout,
                    [&](uint8_t* out,size_t len,uint64_t first){
                        if (first >= std::min(32u,tx.packets_per_dma)*packet_ticks) stopped=true;
                        else ++preload;
                        producer(out,len,first);
                    });
                if (!stopped || preload!=std::min(32u,tx.packets_per_dma) || future.samples_per_channel ||
                    future.first_tick || future.last_tick || future.packets || future.dma_count!=1)
                    throw std::runtime_error("future armed STOP did not settle to zero samples");
            }
            std::cout<<"PASS_TX_STOP_EMPTY_ARMED mask="<<mask<<" future_reopens=2\n";
        }
        if(timed_rx) {
            rx.timed_start=true;
            rx.start_tick=device.getTimeNow()+rx.sample_rate_hz/4;
            tx.first_tick=rx.start_tick+rx.sample_rate_hz/10;
            std::cout<<"TIMED_DUPLEX requested_rx_tick="<<rx.start_tick<<" requested_tx_tick="<<tx.first_tick<<'\n';
        }
        uint64_t checked=0,first_rx_data_tick=0,last_rx_data_tick=0;
        uint16_t first_code=0,previous=0;
        bool started=false,ended=false;
        auto consumer=[&](const uint8_t* bytes,size_t size) {
            for(size_t packet=0;packet<size;packet+=4096) {
                const auto header=sdr::driver::u230::decode_iq_header(bytes+packet,4096,false);
                for(size_t at=packet+16;at<packet+4096;at+=stride) {
                    unsigned v[4]{};
                    for(unsigned c=0;c<channels*2;++c)v[c]=unsigned(sdr::driver::u230::iq_load_le(bytes+at+2*c,2))&4095;
                    if(!(v[0]|v[1]|v[2]|v[3])) {
                        if(started)ended=true;
                        continue;
                    }
                    if(ended)throw std::runtime_error("zero gap inside loopback TX payload");
                    const auto base=uint16_t(v[0]^(mask==2 ? 0x555 : 0));
                    if(v[0]+v[1]!=4095 || (channels==2 && (v[2]+v[3]!=4095 || (v[0]^0x555)!=v[2])) ||
                       (started && base!=(previous==2047?1:previous+1)))
                        throw std::runtime_error("loopback physical channel/lane discontinuity after "+std::to_string(checked));
                    const auto sample_tick=header.timestamp+(at-packet-16)/stride;
                    if(!started) {
                        first_rx_data_tick=sample_tick;
                        first_code=base;
                    }
                    else if(sample_tick!=last_rx_data_tick+1)
                        throw std::runtime_error("loopback RX timestamp discontinuity");
                    last_rx_data_tick=sample_tick;
                    previous=base;started=true;++checked;
                }
            }
        };
        if(!duplex_stop.empty()) {
            using Clock=std::chrono::steady_clock;
            using namespace std::chrono_literals;
            constexpr unsigned stop_rx=1, stop_tx=2, stop_both=stop_rx|stop_tx;
            const auto witness_ticks=uint64_t(2)*rx.packets_per_dma*packet_ticks;
            rx.packet_count=tx.packet_count=0;
            rx.timed_start=true;
            if (tx_fault_recovery) {
                auto fault_tx=tx;
                fault_tx.first_tick=device.getTimeNow()+tx.sample_rate_hz/20;
                bool injected=false, fault_reported=false;
                try {
                    (void)device.transmitTxUntilStopped(fault_tx,[&]{return injected;},2s,
                        [&](uint8_t* data,size_t size,uint64_t first) {
                            if (first==32*packet_ticks) {
                                // Let the scheduled 32-packet preload play out
                                // before providing a second request or EOB.
                                std::this_thread::sleep_for(150ms);
                                injected=true;
                            }
                            producer(data,size,first);
                        });
                } catch (const sdr::api::U230StateError& error) {
                    if (!injected || std::string(error.what())!="U230 TX parser/player fault at STOP") throw;
                    fault_reported=true;
                }
                if (!injected || !fault_reported || device.readAxi32(mode_diagnostics)!=0x7b)
                    throw std::runtime_error("TX starvation failed to report a fault or restore common mode readiness");
                // An explicit public mask write still goes through the paired gate.
                device.writeAxi32(0x44a20010,mask==3 ? 1 : 3);
                const auto empty=device.transmitTxUntilStopped(tx,[]{return true;},2s,producer);
                if (empty.packets || empty.samples_per_channel || empty.dma_count)
                    throw std::runtime_error("TX fault recovery reused stale samples");
                std::cout<<"PASS_TX_FAULT_RECOVERY mask="<<mask<<" clean_ack=1 common_mask_write=1 empty_reopen=1\n";
            }
            for(unsigned round=1;round<=2;++round) {
                const auto reset_window=[&]{
                    checked=first_rx_data_tick=last_rx_data_tick=0;
                    first_code=previous=0;
                    started=ended=false;
                };
                reset_window();
                uint64_t delivered=0;
                uint64_t old_first=0,old_last=0,old_checked=0;
                uint16_t old_code=0;
                bool old_ended=false, split_seen=false;
                const auto save_window=[&]{
                    old_first=first_rx_data_tick;old_last=last_rx_data_tick;old_checked=checked;
                    old_code=first_code;old_ended=ended;
                    reset_window();
                };
                std::atomic<unsigned> stop{0};
                std::atomic<uint64_t> rx_seen{0},rx_tick{0},rx_split_at{0},second_seen{0};
                rx.start_tick=device.getTimeNow()+rx.sample_rate_hz/4;
                tx.first_tick=rx.start_tick+rx.sample_rate_hz/10;
                const auto deadline=Clock::now()+3s;
                const auto requested=[&](unsigned direction){return (stop.load()&direction) || Clock::now()>=deadline;};
                const auto done=[](auto& worker){return worker.wait_for(0ms)==std::future_status::ready;};
                const auto start_rx=[&](auto config) {return std::async(std::launch::async,[&,config]{
                    return device.receiveRxUntilStopped(config,[&]{return requested(stop_rx);},2s,
                        [&](const uint8_t* data,size_t size){
                            const auto split=rx_split_at.load();
                            if(!split || split_seen) consumer(data,size);
                            else for(size_t p=0;p<size;p+=4096) {
                                if(!split_seen && sdr::driver::u230::decode_iq_header(data+p,4096,false).timestamp>=split) {
                                    save_window();
                                    split_seen=true;
                                }
                                consumer(data+p,4096);
                            }
                            const auto last=sdr::driver::u230::decode_iq_header(data+size-4096,4096,false);
                            delivered+=size/4096;
                            rx_tick.store(last.timestamp+packet_ticks-1);
                            (split_seen ? second_seen : rx_seen).store(checked);
                        });
                });};
                const auto start_tx=[&](auto config) {return std::async(std::launch::async,[&,config]{
                    return device.transmitTxUntilStopped(config,[&]{return requested(stop_tx);},2s,producer);
                });};
                auto rx_worker=start_rx(rx);
                auto tx_worker=start_tx(tx);
                const auto wait=[&](auto condition,unsigned survivors,const char* stage) {
                    while(!condition()) {
                        // Surface the failed direction's exception ahead of a secondary timeout.
                        if((survivors&stop_rx) && done(rx_worker)) {
                            (void)rx_worker.get();
                            throw std::runtime_error("RX stopped before requested");
                        }
                        if((survivors&stop_tx) && done(tx_worker)) {
                            (void)tx_worker.get();
                            throw std::runtime_error("TX stopped before requested");
                        }
                        if(Clock::now()>=deadline) throw std::runtime_error(std::string("dual STOP timeout: ")+stage+
                            " rx_checked="+std::to_string(rx_seen.load())+" rx_last="+std::to_string(rx_tick.load()));
                        std::this_thread::sleep_for(1ms);
                    }
                };
                sdr::api::U230RxStreamReport rr;
                sdr::api::U230TxStreamReport tr;
                sdr::api::U230TxStreamReport prior_tx;
                uint64_t expected_rx=rx.start_tick, expected_tx=tx.first_tick;
                uint64_t survivor_after=0;
                try {
                    wait([&]{return rx_seen.load()>=count*packet_ticks;},stop_both,"overlap");
                    if(duplex_stop=="rx-first") {
                        stop.store(stop_rx);
                        wait([&]{return done(rx_worker);},stop_tx,"RX settlement");
                        rr=rx_worker.get();
                        const auto rx_settled=device.getTimeNow();
                        if(peer_reopen) {
                            if(!rr.packets || rr.packets!=delivered || rr.first_tick!=rx.start_tick || ended ||
                               last_rx_data_tick!=rr.last_tick || first_code!=code(0))
                                throw std::runtime_error("first RX window did not end on live TX data");
                            auto reopened=rx;
                            expected_rx=reopened.start_tick=rx_settled+rx.sample_rate_hz/10;
                            delivered=0;rx_seen.store(0);save_window();
                            stop.store(0);
                            rx_worker=start_rx(reopened);
                            wait([&]{return rx_seen.load()>=count*packet_ticks;},stop_both,"RX reopen on live TX");
                            stop.store(stop_rx);
                            wait([&]{return done(rx_worker);},stop_tx,"second RX settlement");
                            rr=rx_worker.get();
                            survivor_after=device.getTimeNow()+witness_ticks;
                        } else survivor_after=rx_settled+witness_ticks;
                        const auto dwell=Clock::now()+50ms;
                        wait([&]{return Clock::now()>=dwell;},stop_tx,"continued TX");
                    } else if(duplex_stop=="tx-first") {
                        stop.store(stop_tx);
                        wait([&]{return done(tx_worker);},stop_rx,"TX settlement");
                        tr=tx_worker.get();
                        survivor_after=device.getTimeNow()+witness_ticks;
                        wait([&]{return rx_tick.load()>=survivor_after;},stop_rx,"continued RX");
                        if(peer_reopen) {
                            prior_tx=tr;
                            auto reopened=tx;
                            expected_tx=reopened.first_tick=device.getTimeNow()+tx.sample_rate_hz/10;
                            rx_split_at.store(expected_tx-2*packet_ticks);
                            stop.store(0);
                            tx_worker=start_tx(reopened);
                            wait([&]{return second_seen.load()>=count*packet_ticks;},stop_both,"TX reopen on live RX");
                            stop.store(stop_tx);
                            wait([&]{return done(tx_worker);},stop_rx,"second TX settlement");
                            tr=tx_worker.get();
                            survivor_after=device.getTimeNow()+witness_ticks;
                            wait([&]{return rx_tick.load()>=survivor_after;},stop_rx,"RX after second TX");
                        }
                    }
                    if(Clock::now()>=deadline) throw std::runtime_error("dual STOP exceeded stimulus deadline");
                    stop.store(stop_both); // One publication for the concurrent request case.
                    if(rx_worker.valid()) rr=rx_worker.get();
                    if(tx_worker.valid()) tr=tx_worker.get();
                } catch(...) {
                    stop.store(stop_both);
                    if(rx_worker.valid()) {
                        try { rr=rx_worker.get(); }
                        catch(const std::exception& e) { std::cerr<<"RX_DRAIN_FAILED "<<e.what()<<'\n'; }
                    }
                    if(tx_worker.valid()) {
                        try { tr=tx_worker.get(); }
                        catch(const std::exception& e) { std::cerr<<"TX_DRAIN_FAILED "<<e.what()<<'\n'; }
                    }
                    std::cerr<<"DUPLEX_STOP_ABORT mask="<<mask<<" order="<<duplex_stop<<" round="<<round
                             <<" rx_requested="<<rx.start_tick<<" rx_first="<<rr.first_tick<<" rx_last="<<rr.last_tick
                             <<" rx_packets="<<rr.packets<<" checked="<<checked<<" first_nonzero="<<first_rx_data_tick
                             <<" last_nonzero="<<last_rx_data_tick<<" tx_requested="<<tx.first_tick
                             <<" tx_first="<<tr.first_tick<<" tx_last="<<tr.last_tick<<" tx_packets="<<tr.packets<<'\n';
                    if (device.info().build_id==recovery_build) {
                        try { std::cerr<<"U230_MODE_DIAGNOSTICS value="<<device.readAxi32(mode_diagnostics)<<'\n'; }
                        catch (const std::exception& e) { std::cerr<<"U230_MODE_DIAGNOSTICS_FAILED "<<e.what()<<'\n'; }
                    }
                    throw;
                }
                const bool reopened_rx=peer_reopen && duplex_stop=="rx-first";
                const auto expected_code=reopened_rx ? code(expected_rx-old_first) : code(0);
                const auto tx_origin=reopened_rx ? old_first : first_rx_data_tick;
                if(!tr.queued_dma || !tr.packets || tr.dma_count<2 || tr.first_tick!=expected_tx ||
                   tr.samples_per_channel!=tr.packets*packet_ticks || tr.last_tick!=tr.first_tick+tr.samples_per_channel-1 ||
                   !rr.packets || !rr.dma_count || rr.packets!=delivered || rr.first_tick!=expected_rx ||
                   rr.samples_per_channel!=rr.packets*packet_ticks || rr.last_tick!=rr.first_tick+rr.samples_per_channel-1 ||
                   checked<count*packet_ticks || first_code!=expected_code || tx_origin<tr.first_tick ||
                   tx_origin-tr.first_tick>=packet_ticks || ((device.readAxi32(rx_status)>>4)&15)!=0)
                    throw std::runtime_error("dual STOP sample, timing, or settlement mismatch");
                const auto latency=tx_origin-tr.first_tick;
                const auto tx_loopback_end=tr.last_tick+latency;
                if(last_rx_data_tick!=std::min(rr.last_tick,tx_loopback_end) ||
                   (duplex_stop=="rx-first" && (ended || tr.last_tick<survivor_after)) ||
                   (duplex_stop=="tx-first" && (!ended || checked!=tr.samples_per_channel || rr.last_tick<survivor_after)))
                    throw std::runtime_error("dual STOP peer progress or loopback tail mismatch");
                if(peer_reopen) {
                    if(reopened_rx ? (first_rx_data_tick!=expected_rx || checked!=rr.samples_per_channel) :
                       (!split_seen || !old_ended || prior_tx.first_tick!=tx.first_tick ||
                        old_code!=code(0) || old_checked!=prior_tx.samples_per_channel ||
                        old_first!=prior_tx.first_tick+latency || old_last!=prior_tx.last_tick+latency))
                        throw std::runtime_error("reopened stream did not preserve the surviving peer data");
                    std::cout<<"PASS_PEER_REOPEN mask="<<mask<<" order="<<duplex_stop<<" round="<<round
                             <<" old_checked="<<old_checked<<" reopened_checked="<<checked<<'\n';
                }
                std::cout<<"PASS_DUPLEX_STOP mask="<<mask<<" order="<<duplex_stop<<" round="<<round
                         <<" rx_packets="<<rr.packets<<" rx_dma="<<rr.dma_count<<" rx_last="<<rr.last_tick
                         <<" tx_packets="<<tr.packets<<" tx_dma="<<tr.dma_count<<" tx_last="<<tr.last_tick
                         <<" checked="<<checked<<" delay="<<latency<<" survivor_target="<<survivor_after<<'\n';
            }
            return 0;
        }
        std::exception_ptr rx_error,tx_error;
        sdr::api::U230RxStreamReport rx_report;
        sdr::api::U230TxStreamReport tx_report;
        std::thread reader;
        const auto begin=std::chrono::steady_clock::now();
        if(duplex)reader=std::thread([&] {
            try {
                if(!rx_stop_isolation) {
                    rx_report=device.receiveRxStream(rx,consumer);
                    return;
                }

                uint64_t delivered=0,short_segments=0,last_segment_packets=0;
                const auto stop_deadline=begin+std::chrono::seconds(3);
                rx_report=device.receiveRxUntilStopped(rx,[&] {
                    return checked>=isolation_prefix_packets*packet_ticks ||
                        std::chrono::steady_clock::now()>=stop_deadline;
                },std::chrono::milliseconds(500),[&](const uint8_t* data,size_t size) {
                    last_segment_packets=size/4096;
                    delivered+=last_segment_packets;
                    if(last_segment_packets<rx.packets_per_dma)++short_segments;
                    consumer(data,size);
                });
                const auto stopped_at=device.getTimeNow();
                const auto state=(device.readAxi32(rx_status)>>4)&15;
                const auto tx_last_tick=sdr::driver::u230::checked_last_tick(tx.first_tick,count,packet_ticks);
                if(short_segments!=1 || last_segment_packets>=rx.packets_per_dma ||
                    rx_report.packets!=delivered || checked<isolation_prefix_packets*packet_ticks ||
                    first_code!=code(0) || first_rx_data_tick<tx.first_tick ||
                    first_rx_data_tick-tx.first_tick>=packet_ticks || last_rx_data_tick!=rx_report.last_tick ||
                    last_rx_data_tick>stopped_at || stopped_at>=tx_last_tick || state!=0)
                    throw std::runtime_error("RX STOP did not settle a short tail during active TX: packets="+
                        std::to_string(delivered)+" short="+std::to_string(short_segments)+
                        " checked="+std::to_string(checked)+" state="+std::to_string(state));
                const auto latency=first_rx_data_tick-tx.first_tick;
                std::cout<<"RX_STOP_WINDOW mask="<<mask<<" packets="<<delivered<<" dma="<<rx_report.dma_count
                    <<" tail_packets="<<last_segment_packets<<" checked="<<checked<<" first_tick="<<rx_report.first_tick
                    <<" last_tick="<<rx_report.last_tick<<" stopped_at="<<stopped_at<<" tx_left_ticks="<<tx_last_tick-stopped_at
                    <<" loopback_latency_ticks="<<latency<<'\n';

                // Reopen a fresh generation around the last TX sample; verify the
                // pattern's absolute phase and the transition to zero in the same burst.
                auto reopened=rx;
                reopened.packet_count=isolation_reopen_packets;
                const auto expected=uint64_t(reopened.packet_count/2)*packet_ticks;
                const auto last_loopback_tick=tx_last_tick+latency;
                reopened.start_tick=last_loopback_tick+1-expected;
                if(reopened.start_tick<=stopped_at)
                    throw std::runtime_error("RX STOP consumed the reopen scheduling margin");
                checked=0;started=false;ended=false;
                const auto reopened_report=device.receiveRxStream(reopened,consumer);
                if(reopened_report.packets!=reopened.packet_count || checked!=expected || !ended ||
                    first_rx_data_tick!=reopened.start_tick || last_rx_data_tick!=last_loopback_tick ||
                    first_code!=code(uint64_t(count)*packet_ticks-expected) ||
                    ((device.readAxi32(rx_status)>>4)&15)!=0)
                    throw std::runtime_error("reopened RX did not see the expected TX tail followed by zero");
                std::cout<<"RX_REOPEN_WINDOW mask="<<mask<<" packets="<<reopened_report.packets
                    <<" first_tick="<<reopened_report.first_tick<<" last_tick="<<reopened_report.last_tick
                    <<" checked="<<checked<<" last_data_tick="<<last_rx_data_tick
                    <<" zero_samples="<<reopened_report.samples_per_channel-checked<<'\n';
            }
            catch(...) { rx_error=std::current_exception(); }
        });
        try {
            if(duplex) {
                const auto deadline=begin+std::chrono::seconds(2);
                while(true) {
                    const auto state=(device.readAxi32(rx_status)>>4)&15;
                    if(state==2 || (timed_rx && state==4))break;
                    if(std::chrono::steady_clock::now()>deadline)throw std::runtime_error("RX start timeout");
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            if (tx_stop) {
                bool stop=false;
                tx_report=device.transmitTxUntilStopped(tx,[&]{return stop;},std::chrono::seconds(2),
                    [&](uint8_t* out,size_t bytes,uint64_t first){
                        stop=first>=count*packet_ticks;
                        producer(out,bytes,first);
                    });
            } else if (tx_drain) {
                tx_report=device.transmitTxUntilDrained(tx,std::chrono::seconds(2),
                    [&](uint8_t* out,size_t bytes,uint64_t first) {
                        if (first>=uint64_t(count)*packet_ticks) return false;
                        producer(out,bytes,first);
                        return true;
                    });
            } else tx_report=device.transmitTxStream(tx,producer);
        } catch(...) { tx_error=std::current_exception(); }
        if(reader.joinable())reader.join();
        if(tx_error)std::rethrow_exception(tx_error);
        if(rx_error)std::rethrow_exception(rx_error);
        if(rx_stop_isolation) {
            if(!tx_report.queued_dma || tx_report.packets!=count || tx_report.samples_per_channel!=uint64_t(count)*packet_ticks ||
                tx_report.first_tick!=tx.first_tick || tx_report.last_tick!=tx.first_tick+uint64_t(count)*packet_ticks-1)
                throw std::runtime_error("TX did not finish the scheduled queued burst after RX STOP");
            std::cout<<"PASS_RX_STOP_ISOLATION mask="<<mask<<" tx_packets="<<tx_report.packets
                <<" tx_samples_per_channel="<<tx_report.samples_per_channel<<" tx_first_tick="<<tx_report.first_tick
                <<" tx_last_tick="<<tx_report.last_tick<<" tx_dma="<<tx_report.dma_count<<'\n';
            return 0;
        }
        if(duplex && checked!=tx_report.samples_per_channel)
            throw std::runtime_error("loopback total count mismatch received="+std::to_string(checked)+
                " sent="+std::to_string(tx_report.samples_per_channel));
        if (tx_stop) {
            const auto preload=std::min(32u,tx.packets_per_dma);
            const auto expected=preload+(count-preload)/tx.packets_per_dma*tx.packets_per_dma;
            if (!ended || first_code!=1 || tx_report.packets!=expected ||
                tx_report.dma_count!=2+(expected-preload)/tx.packets_per_dma ||
                tx_report.first_tick!=tx.first_tick || tx_report.last_tick!=tx.first_tick+expected*packet_ticks-1 ||
                last_rx_data_tick-tx_report.last_tick!=first_rx_data_tick-tx_report.first_tick ||
                rx_report.packets!=rx.packet_count || rx_report.last_tick<=last_rx_data_tick)
                throw std::runtime_error("running TX STOP failed packet accounting or RX isolation");
            std::cout<<"PASS_TX_STOP_RUNNING mask="<<mask<<" accepted_packets="<<tx_report.packets
                     <<" samples="<<tx_report.samples_per_channel<<" rx_packets="<<rx_report.packets
                     <<" zero_tail_ticks="<<rx_report.last_tick-last_rx_data_tick<<'\n';
        }
        if (tx_drain) {
            const auto preload=std::min(count,std::min(32u,tx.packets_per_dma));
            const auto expected_dma=2+(uint64_t(count-preload)+tx.packets_per_dma-1)/tx.packets_per_dma;
            if (!ended || first_code!=1 || tx_report.packets!=count || tx_report.bytes!=uint64_t(count)*4096 ||
                tx_report.dma_count!=expected_dma || tx_report.first_tick!=tx.first_tick ||
                tx_report.last_tick!=tx.first_tick+uint64_t(count)*packet_ticks-1 ||
                last_rx_data_tick-tx_report.last_tick!=first_rx_data_tick-tx_report.first_tick ||
                rx_report.packets!=rx.packet_count || rx_report.last_tick<=last_rx_data_tick)
                throw std::runtime_error("drained TX lost packets, timing, or RX isolation");
            std::cout<<"PASS_TX_PACKET_DRAIN mask="<<mask<<" packets="<<tx_report.packets
                     <<" dma="<<tx_report.dma_count<<" checked="<<checked
                     <<" zero_tail_ticks="<<rx_report.last_tick-last_rx_data_tick<<'\n';
        }
        auto seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();
        std::cout<<"PASS_TX"<< (duplex?"_DUPLEX":"_ONLY")<<" packets="<<tx_report.packets
            <<" samples_per_channel="<<tx_report.samples_per_channel<<" first_tick="<<tx_report.first_tick
            <<" last_tick="<<tx_report.last_tick<<" dma_count="<<tx_report.dma_count
            <<" max_reissue_gap_ns="<<tx_report.max_reissue_gap_ns
            <<" queued_dma="<<tx_report.queued_dma<<" max_fill_ns="<<tx_report.max_fill_ns<<" max_dma_wait_ns="<<tx_report.max_dma_wait_ns
            <<" rx_packets="<<rx_report.packets<<" rx_first_tick="<<rx_report.first_tick
            <<" loopback_checked="<<checked<<" first_rx_data_tick="<<first_rx_data_tick
            <<" last_rx_data_tick="<<last_rx_data_tick
            <<" loopback_latency_ticks="<<(int64_t(first_rx_data_tick)-int64_t(tx_report.first_tick))<<" elapsed_s="<<seconds<<'\n';
        return 0;
    } catch(const std::exception& error) {
        std::cerr<<"FAIL_TX_DUPLEX "<<error.what()<<'\n';return 1;
    }
}
