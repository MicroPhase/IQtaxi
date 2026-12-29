#include "../src/driver/U230/u230_tx_dma_pump.hpp"
#include <cassert>
#include <cstring>
#include <deque>
#include <iostream>
#include <vector>
using namespace sdr;
static void ordered_stop_seals_submitted_prefix(bool empty, bool armed_stop=false, bool stop_on_submit=false) {
    using clock=std::chrono::steady_clock;
    api::U230TxStreamOptions opts;
    opts.packet_count=0;opts.packets_per_dma=8;opts.queue_depth=3;
    std::vector<std::vector<uint8_t>> buffers(3,std::vector<uint8_t>(8*4096));
    std::deque<driver::u230::QueuedTxCompletion> pending;
    unsigned data=0, eob=0, filled=0, started=0;
    bool stop=empty;
    const auto result=driver::u230::run_tx_ordered_pump(opts,1000,clock::now(),
        std::chrono::milliseconds(100),
        [&](unsigned slot){return buffers.at(slot).data();},
        [&](unsigned slot,unsigned bytes){
            if(bytes==16) {
                assert(slot==2 && pending.size()==unsigned(stop_on_submit) && eob++==0);
                const auto* p=buffers[slot].data();
                assert(driver::u230::iq_load_le(p,8)==0x55e4000800000010ULL);
                assert(driver::u230::iq_load_le(p+8,8)==0);
            } else {
                assert(slot!=2 && bytes==8*4096 && data++==0);
                if(armed_stop || stop_on_submit)stop=true;
            }
            pending.push_back({slot,bytes,0});
        },
        [&](auto){auto entry=pending.front();pending.pop_front();return entry;},
        [&]{++started;},[&]{return stop;},[&](auto,bool){return armed_stop;},
        [&](uint8_t*,size_t,uint64_t){if(++filled==9)stop=true;});
    if(empty)assert(!started && !data && !eob && !result.report.packets);
    else if(armed_stop)assert(started==1 && data==1 && !eob && result.unstarted && !result.report.packets);
    else assert(started==1 && data==1 && eob==1 && filled==(stop_on_submit?8:9) && pending.empty() &&
                result.report.packets==8 && result.report.bytes==8*4096 && result.report.dma_count==2);
}
static void ordered_stop_at_submit_boundary() {
    using clock=std::chrono::steady_clock;
    api::U230TxStreamOptions opts;
    opts.packet_count=0;opts.packets_per_dma=1;opts.queue_depth=3;
    std::vector<std::vector<uint8_t>> buffers(3,std::vector<uint8_t>(4096));
    std::deque<driver::u230::QueuedTxCompletion> pending;
    unsigned fills=0, probes=0, markers=0;
    auto result=driver::u230::run_tx_ordered_pump(opts,1000,clock::now(),
        std::chrono::milliseconds(100),[&](unsigned slot){return buffers.at(slot).data();},
        [&](unsigned slot,unsigned bytes){pending.push_back({slot,bytes,0});markers+=bytes==16;},
        [&](auto){assert(!pending.empty());auto item=pending.front();pending.pop_front();return item;},
        []{},[&]{return fills>=2 && ++probes>=3;},[](auto,bool){return false;},
        [&](uint8_t*,size_t,uint64_t){++fills;});
    assert(markers==1 && pending.empty() && result.report.packets==1);
}
static void buffered_tx_submits_before_launch() {
    using clock = std::chrono::steady_clock;
    using namespace std::chrono_literals;
    api::U230TxStreamOptions options;
    options.packet_count = 0;
    options.packets_per_dma = 64;
    options.queue_depth = 3;
    std::vector<std::vector<uint8_t>> buffers(3, std::vector<uint8_t>(64*4096));
    const auto launch = clock::now() + 3s;
    std::vector<unsigned> submitted;
    unsigned reaps = 0;
    const auto result = driver::u230::run_tx_ordered_pump(options, 1000, launch, 100ms,
        [&](unsigned slot) { return buffers.at(slot).data(); },
        [&](unsigned, unsigned bytes) {
            assert(clock::now() < launch);
            submitted.push_back(bytes);
        },
        [&](auto) {
            ++reaps;
            return driver::u230::QueuedTxCompletion{0, 0, -EAGAIN};
        },
        [] {}, [&] { return submitted.size() == 2 || clock::now() >= launch; },
        [](auto, bool has_payload) { assert(has_payload); return true; },
        [](uint8_t*, size_t, uint64_t) {}, true);
    assert((submitted == std::vector<unsigned>{32*4096, 64*4096}));
    assert(result.unstarted && result.report.packets == 0 && reaps == 0);
}
static void ordered_source_drains_complete_packets(unsigned total, bool buffered) {
    using namespace std::chrono_literals;
    using clock = std::chrono::steady_clock;
    constexpr unsigned packet_size = 4096;
    api::U230TxStreamOptions options;
    options.packet_count = 0;
    options.channel_mask = 3;
    options.packets_per_dma = 8;
    options.queue_depth = 3;
    std::vector<std::vector<uint8_t>> buffers(3, std::vector<uint8_t>(8 * packet_size));
    std::deque<driver::u230::QueuedTxCompletion> pending;
    std::vector<unsigned> lengths;
    unsigned produced = 0, submitted = 0, starts = 0, markers = 0;
    bool exhausted = false;
    const auto launch = clock::now() + 2ms;
    const auto result = driver::u230::run_tx_ordered_pump(options, 1000, launch, 100ms,
        [&](unsigned slot) { return buffers.at(slot).data(); },
        [&](unsigned slot, unsigned bytes) {
            const auto* packet = buffers.at(slot).data();
            if (bytes == 16) {
                assert(slot == 2 && exhausted && submitted == produced);
                assert(driver::u230::iq_load_le(packet, 8) == (0x55e4000000000010ULL | (uint64_t(uint16_t(submitted)) << 32)));
                assert(driver::u230::iq_load_le(packet + 8, 8) == 0);
                ++markers;
            } else {
                assert(slot < 2 && bytes && bytes % packet_size == 0 && starts == 1);
                lengths.push_back(bytes / packet_size);
                for (unsigned offset = 0; offset < bytes; offset += packet_size) {
                    const auto header = driver::u230::decode_iq_header(packet + offset, packet_size, true);
                    assert(header.seq == uint16_t(submitted) && header.timestamp == 1000ULL + submitted * 510ULL);
                    assert(packet[offset + 16] == uint8_t(submitted + 1));
                    ++submitted;
                }
            }
            pending.push_back({slot, bytes, 0});
        },
        [&](auto) { assert(!pending.empty()); auto item = pending.front(); pending.pop_front(); return item; },
        [&] { ++starts; }, {}, [](auto, bool) { assert(false); return false; }, {}, buffered,
        [&](uint8_t* data, size_t bytes, uint64_t first_sample) {
            assert(!exhausted && bytes == 4080 && first_sample == produced * 510);
            if (produced == total) {
                exhausted = true;
                return false;
            }
            *data = static_cast<uint8_t>(++produced);
            return true;
        });
    assert(submitted == total && produced == total && pending.empty());
    assert(starts == unsigned(total != 0) && markers == starts && !result.unstarted);
    std::vector<unsigned> expected_lengths;
    for (unsigned remaining = total; remaining; remaining -= expected_lengths.back())
        expected_lengths.push_back(std::min(8u, remaining));
    assert(lengths == expected_lengths && result.report.packets == total);
    assert(result.report.samples_per_channel == total * 510 && result.report.bytes == total * packet_size);
    assert(result.report.dma_count == lengths.size() + markers);
    assert(result.report.first_tick == (total ? 1000u : 0u));
    assert(result.report.last_tick == (total ? 999u + total * 510 : 0u));
}

static void check_submit_intervals()
{
    driver::u230::TxSubmitIntervals intervals;
    constexpr uint64_t tick = 0x100000007ULL;
    intervals.record(10, 80, 90, 100, tick);
    assert(intervals.gap.n == 0);
    intervals.record(900, 1800, 1850, 2000, tick + 3060);
    intervals.record(2010, 2011, 2012, 2013, tick + 6120);
    assert(intervals.gap.n == 2 && intervals.gap.low == 13 && intervals.gap.high == 1900);
    assert(intervals.worst.tick == tick + 3060 && intervals.worst.end_us == 2000);
    assert(intervals.worst.pre_fill_us == 800 && intervals.worst.fill_us == 900);
    assert(intervals.worst.pre_submit_us == 50 && intervals.worst.submit_us == 150);
    intervals.record(2013, 2013, 2013, 2013, tick + 9180);
    assert(intervals.gap.n == 3 && intervals.gap.low == 0 && intervals.worst.end_us == 2000);
}

static void detects_running_fault(unsigned status, bool before_launch) {
    using namespace std::chrono_literals;
    using clock = std::chrono::steady_clock;
    api::U230TxStreamOptions opts;
    opts.packet_count=0; opts.packets_per_dma=1; opts.queue_depth=3;
    std::array<std::array<uint8_t,4096>,3> buffers{};
    std::deque<driver::u230::QueuedTxCompletion> pending;
    unsigned iq=0, markers=0, probes=0;
    driver::u230::TxHistory history(16);
    bool failed=false;
    try {
        driver::u230::run_tx_ordered_pump(opts, 1000, clock::now()+(before_launch ? 2s : -2s),
            100ms, [&](unsigned slot){return buffers.at(slot).data();},
            [&](unsigned slot, unsigned bytes) {
                pending.push_back({slot,bytes,0});
                if (bytes==16) ++markers; else ++iq;
            },
            [&](auto){auto item=pending.front(); pending.pop_front(); return item;},
            []{}, [&]{return iq>=5;}, [](auto,bool){return false;},
            [](uint8_t*,size_t,uint64_t){}, true, {}, [&]{++probes; return status;}, &history);
    } catch (const std::runtime_error& e) {
        failed=std::string(e.what()).find("parser/player fault during playback")!=std::string::npos;
    }
    const bool fault=!before_launch && (status & 0x18);
    assert(failed==fault);
    assert(probes==(before_launch ? 0u : 1u));
    assert(iq==(fault ? 1u : 5u) && markers==(fault ? 0u : 1u));
    if (driver::u230::latency_enabled()) {
        const auto* first = history.find(1000);
        assert(first && first->end_us && (first->reaped_us == 0) == fault);
        assert(!history.find(1000 + iq * driver::u230::ticks_per_packet(opts.channel_mask)));
    }
}

static void check_first_fault_history() {
    using namespace driver::u230;
    TxHistory history(3);
    constexpr uint64_t tick = 0x100000001ULL;
    TxBatchTiming batch;
    batch.take({100,7520,7533,600,102,7525,true});
    batch.take({7534,7521,7536,0,7536,7525,false});
    history.post(0, tick, 1020, 50, 55, 0, {});
    history.reap(0, 60);
    history.post(0, tick+1020, 3060, 7533, 7539, 7484, batch);
    history.post(1, tick+4080, 1020, 32000, 32001, 24462, {});
    assert(history.find(tick+1019)->reaped_us == 60);
    const auto* next = history.find(tick+1020);
    assert(next && next->batch.wait_us == 7420 && next->batch.partial == 600);
    // A later packet can have higher age simply because it waited in the
    // queue. Preserve the actual waiter across a batch and DMA slot reuse.
    assert(next->batch.handoff.partial == 600 && next->batch.handoff.waited);
    assert(next->batch.handoff.published_us == 7525);
    assert(next->batch.handoff.dispatch_us() == 8);
    assert(next->batch.lock_us == 2 && next->batch.age_us == 15);
    assert(next->gap_us == 7484 && next->reaped_us == 0);
    history.reap(0, 32012);
    assert(history.find(tick+4079)->reaped_us == 32012);
    assert(!history.find(tick+5100));
    history.post(0, tick+5100, 510, 33000, 33005, 1004, {});
    assert(!history.find(tick) && history.find(tick+5609));
    history.reset();
    assert(!history.find(tick+5100));
}

// Three packets per DMA. A completion returns host memory, not a TX RAM
// slot. The eleventh batch would exceed 31 packets plus the reserved EOB.
static void startup_credit_bounds_iq_before_launch(bool enable) {
    using namespace std::chrono_literals;
    using clock=std::chrono::steady_clock;
    api::U230TxStreamOptions opts;
    opts.packet_count=0; opts.packets_per_dma=3; opts.queue_depth=3;
    opts.channel_mask=1; opts.sample_rate_hz=7680000;
    std::vector<std::vector<uint8_t>> slots(3,std::vector<uint8_t>(3*4096));
    std::deque<driver::u230::QueuedTxCompletion> pending;
    unsigned produced=0, early=0, sent=0, markers=0;
    const auto launch=clock::now()+50ms;
    auto result=driver::u230::run_tx_ordered_pump(opts,30720,launch,200ms,
        [&](unsigned slot){return slots.at(slot).data();},
        [&](unsigned slot,unsigned bytes){
            if(bytes==16) {
                assert(slot==2 && sent==33);
                ++markers;
            } else {
                assert(slot<2 && bytes==12288);
                for(auto req:pending) assert(req.slot!=slot);
                if(clock::now()<launch) early+=3;
                auto header=driver::u230::decode_iq_header(slots[slot].data(),4096,true);
                assert(header.timestamp==30720+sent*1020);
                sent+=3;
            }
            pending.push_back({slot,bytes,0});
        },
        [&](auto){assert(!pending.empty()); auto c=pending.front();pending.pop_front();return c;},
        []{}, {}, [](auto,bool){assert(false);return false;}, {},false,
        [&](uint8_t*,size_t,uint64_t){return produced++<33;},
        {},nullptr,false,enable ? 31u : 0u);
    assert(early==(enable ? 30u : 3u));
    assert(markers==1 && pending.empty() && result.report.packets==33);
}

int main() {
 startup_credit_bounds_iq_before_launch(false);
 startup_credit_bounds_iq_before_launch(true);
    check_first_fault_history();
    detects_running_fault(0x9,false);
    detects_running_fault(0x11,false);
    detects_running_fault(0x1,false);
    detects_running_fault(0x9,true);
    check_submit_intervals();
 for (bool buffered : {false, true}) {
     for (unsigned total : {0u, 5u, 8u, 13u, 16u, 65539u})
         ordered_source_drains_complete_packets(total, buffered);
 }
 buffered_tx_submits_before_launch();
 ordered_stop_seals_submitted_prefix(true);
 ordered_stop_seals_submitted_prefix(false,true);
 ordered_stop_seals_submitted_prefix(false);
 ordered_stop_seals_submitted_prefix(false,false,true);
 ordered_stop_at_submit_boundary();
 for(unsigned mask: {1u,2u,3u}) {
 const uint64_t step=mask==3?510:1020;
    api::U230TxStreamOptions options;
    options.packet_count=mask==2?65538:49;options.channel_mask=mask;options.packets_per_dma=8;options.queue_depth=4;
    std::vector<std::vector<uint8_t>> slots(4,std::vector<uint8_t>(8*4096));
    struct Request {unsigned slot,bytes;};std::deque<Request> pending;
    bool owned[4]={};bool started=false,continued=false;
    unsigned high=0,submitted=0,reaped=0;uint64_t first=0x1ffffff00ull;
    auto report=driver::u230::run_tx_queued_pump(options,first,
        [&](unsigned slot){return slots[slot].data();},
        [&](unsigned slot,unsigned bytes){
            assert(started && !owned[slot]);
            if(submitted)assert(continued);
            // Verify the entire DMA buffer when it becomes device-owned.
            for(unsigned off=0;off<bytes;off+=4096) {
                const auto header=driver::u230::decode_iq_header(slots[slot].data()+off,4096,true);
                assert(header.seq==uint16_t(submitted));
                assert(header.timestamp==first+uint64_t(submitted)*step);
                for(unsigned b=16;b<4096;++b)assert(slots[slot][off+b]==uint8_t(submitted));
                submitted++;
            }
            owned[slot]=true;pending.push_back({slot,bytes});
            high=std::max(high,unsigned(pending.size()));
        },
        [&] {
            assert(!pending.empty());auto req=pending.front();pending.pop_front();
            owned[req.slot]=false;reaped++;
            return driver::u230::QueuedTxCompletion{req.slot,req.bytes,0};
        },
        [&]{assert(!started && !submitted);started=true;},
        [&]{assert(started && reaped==1);continued=true;},
        [&](uint8_t* out,size_t bytes,uint64_t sample) {
            for(unsigned n=0;n<4;++n)
                if(uintptr_t(out)>=uintptr_t(slots[n].data()) && uintptr_t(out)<uintptr_t(slots[n].data()+slots[n].size()))assert(!owned[n]);
            std::memset(out,int(sample/step),bytes);
        });
    assert(submitted==options.packet_count && report.packets==options.packet_count && report.samples_per_channel==uint64_t(options.packet_count)*step);
    assert(report.last_tick==first+uint64_t(options.packet_count)*step-1 && high==4 && report.queued_dma);
    // A bad completion must never hand the slot back to the producer.
    bool failed=false;
    try {
        driver::u230::run_tx_queued_pump(options,first,
            [&](unsigned slot){return slots[slot].data();},
            [](unsigned,unsigned){},
            []{return driver::u230::QueuedTxCompletion{0,16,-5};},
            []{},[]{},[](uint8_t*,size_t,uint64_t){});
    }catch(const std::runtime_error& e){failed=std::string(e.what()).find("ownership retained")!=std::string::npos;}
    assert(failed);
    std::cout<<"PASS_TX_QUEUED_PUMP preload, queue ahead, coherent headers, ownership, short/error retention\n";
 }
}
