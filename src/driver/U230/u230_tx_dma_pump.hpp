#pragma once
#include "u230_latency.hpp"

#include "sdr/api/U230TxStream.hpp"
#include "u230_iq_protocol.hpp"
#include "u230_channel_mode.hpp"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <array>
#include <cerrno>
#include <system_error>
#include <thread>
#include <stdexcept>
#include <string>
#include <vector>

namespace sdr { namespace driver { namespace u230 {
struct QueuedTxCompletion { unsigned slot, bytes; int error; };

// A slot is writable only before submit or after its matching reap. Prepare
// several buffers before START; preload at most 32 packets before the future
// launch, then post the remaining requests at the continuation callback. This
// bounds the initial H2C stall while keeping DMA completion out of the refill
// deadline: other submitted slots cover producer/IRQ/userspace latency.
template<class Map, class Submit, class Reap, class Start, class Continue>
api::U230TxStreamReport run_tx_queued_pump(
    const api::U230TxStreamOptions& options, uint64_t first_tick,
    Map map, Submit submit, Reap reap, Start start, Continue continue_stream,
    const api::U230TxPayloadProducer& produce)
{
    if (!produce || !options.packet_count || !options.packets_per_dma ||
        options.packets_per_dma>1024 || options.queue_depth<2 || options.queue_depth>16 ||
        !valid_channel_mask(options.channel_mask))
        throw std::invalid_argument("invalid queued U230 TX options");
    (void)checked_last_tick(first_tick,options.packet_count,u230::ticks_per_packet(options.channel_mask));
    using clock=std::chrono::steady_clock;
    const unsigned depth=options.queue_depth;
    const uint64_t ticks_per_packet=u230::ticks_per_packet(options.channel_mask);
    struct Request { unsigned slot=0, bytes=0, first=0; };
    std::vector<uint8_t*> buffers(depth);
    std::vector<Request> prepared, expected(depth);
    prepared.reserve(depth+1);
    api::U230TxStreamReport report;
    report.first_tick=first_tick;report.queued_dma=true;
    unsigned generated=0, head=0, tail=0, pending=0;
    const auto prepare=[&](unsigned slot, unsigned limit) {
        const auto begin=clock::now();
        Request req{slot,std::min(limit,options.packet_count-generated)*4096,generated};
        for(unsigned off=0;off<req.bytes;off+=4096) {
            const uint64_t sample=uint64_t(generated)*ticks_per_packet;
            auto* packet=buffers[slot]+off;
            produce(packet+16,4080,sample);
            encode_iq_header(packet,true,{4096,0,uint16_t(generated),first_tick+sample});
            ++generated;
        }
        report.max_fill_ns=std::max(report.max_fill_ns,uint64_t(
            std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-begin).count()));
        return req;
    };
    const auto post=[&](const Request& req) {
        submit(req.slot,req.bytes);
        expected[head++%depth]=req;++pending;
    };
    const auto complete=[&] {
        const auto begin=clock::now();
        const auto got=reap();
        report.max_dma_wait_ns=std::max(report.max_dma_wait_ns,uint64_t(
            std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-begin).count()));
        const auto req=expected[tail%depth];
        if(got.error || got.slot!=req.slot || got.bytes!=req.bytes)
            throw std::runtime_error("queued TX failed/short/out-of-order completion; ownership retained; first_packet="+
                std::to_string(req.first)+" slot="+std::to_string(got.slot)+
                " expected_slot="+std::to_string(req.slot)+" bytes="+std::to_string(got.bytes)+
                " expected_bytes="+std::to_string(req.bytes)+" error="+std::to_string(got.error));
        ++tail;--pending;++report.dma_count;
        report.bytes+=req.bytes;report.packets+=req.bytes/4096;
        report.samples_per_channel+=uint64_t(req.bytes/4096)*ticks_per_packet;
        report.last_tick=first_tick+report.samples_per_channel-1;
        return req.slot;
    };
    try {
        for(unsigned slot=0;slot<depth;++slot) {
            buffers[slot]=map(slot);
            if(!buffers[slot])throw std::runtime_error("TX ring mapping unavailable");
            std::memset(buffers[slot],0,options.packets_per_dma*4096);
            if(generated<options.packet_count)
                prepared.push_back(prepare(slot,slot ? options.packets_per_dma : std::min(32u,options.packets_per_dma)));
        }
        start();
        post(prepared.front());
        const auto first_slot=complete(); // Bounded preload completes before launch.
        if(generated<options.packet_count)prepared.push_back(prepare(first_slot,options.packets_per_dma));
        if(prepared.size()>1) {
            continue_stream();
            for(unsigned n=1;n<prepared.size();++n)post(prepared[n]);
        }
        while(pending) {
            const auto slot=complete();
            const auto begin=clock::now();
            if(generated<options.packet_count)post(prepare(slot,options.packets_per_dma));
            report.max_reissue_gap_ns=std::max(report.max_reissue_gap_ns,uint64_t(
                std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-begin).count()));
        }
        return report;
    } catch(const std::exception& e) {
        throw std::runtime_error(std::string(e.what())+" TX_QUEUE packets_completed="+
            std::to_string(report.packets)+" generated="+std::to_string(generated)+
            " pending="+std::to_string(pending)+" max_fill_ns="+std::to_string(report.max_fill_ns)+
            " max_service_ns="+std::to_string(report.max_reissue_gap_ns));
    }
}

struct OrderedTxResult {
    api::U230TxStreamReport report;
    std::chrono::steady_clock::time_point deadline;
    bool unstarted = false;
};

// One synchronous producer owns the H2C direction. A stop predicate is sampled
// before SUBMIT in predicate mode. In source mode every returned packet
// belongs to the stream and the last DMA request may contain fewer packets.
template<class Map, class Submit, class Reap, class Start, class StopUnstarted>
OrderedTxResult run_tx_ordered_pump(const api::U230TxStreamOptions& options,
        uint64_t first_tick, std::chrono::steady_clock::time_point launch,
        std::chrono::milliseconds stop_timeout, Map map, Submit submit,
        Reap reap, Start start, const std::function<bool()>& should_stop,
        StopUnstarted stop_unstarted, const api::U230TxPayloadProducer& produce,
        bool completion_buffer = false, const api::U230TxPacketSource& source = {})
{
    using clock = std::chrono::steady_clock;
    struct Request { unsigned slot, bytes; };
    if (options.packet_count || options.queue_depth<2 || options.queue_depth>16 ||
        !options.packets_per_dma || options.packets_per_dma>1024 || (!source && (!should_stop || !produce)) ||
        (source && (should_stop || produce)))
        throw std::invalid_argument("invalid ordered U230 TX pump options");
    const auto step=ticks_per_packet(options.channel_mask);
    const unsigned eob_slot=options.queue_depth-1;
    std::array<uint8_t*,16> buffers{};
    std::array<Request,16> queue{};
    std::array<bool,16> owned{};
    unsigned read=0, write=0, pending=0;
    uint64_t accepted=0;
    const bool metrics=latency_enabled();
    SessionMetric depth_metric("tx_pending_slots"), wait_metric("tx_submit_to_reap_us"),
        margin_metric("tx_est_submit_margin_us"), reap_metric("tx_est_reap_margin_us");
    std::array<int64_t,16> submitted_us{}, target_us{};
    const auto launch_us=std::chrono::duration_cast<std::chrono::microseconds>(launch.time_since_epoch()).count();
    const auto next_progress_deadline=[&] {
        const auto now=clock::now();
        return (completion_buffer ? std::max(now,launch) : now)+std::chrono::seconds(5);
    };
    auto progress_deadline=next_progress_deadline();
    OrderedTxResult result;
    auto& report=result.report;
    report.queued_dma=true;
    const auto stop=[&] {
        if (result.deadline==clock::time_point{} && !source && should_stop())
            result.deadline=clock::now()+stop_timeout;
        return result.deadline!=clock::time_point{};
    };
    const auto check_deadline=[&] {
        if (result.deadline!=clock::time_point{} && clock::now()>=result.deadline)
            throw std::system_error(ETIMEDOUT,std::generic_category(),"U230 ordered TX STOP deadline");
    };
    const auto post=[&](unsigned slot,unsigned bytes) {
        submit(slot,bytes);
        if (metrics && bytes>=4096) {
            submitted_us[slot]=monotonic_us();
            // Estimate from the existing START snapshot. Reaping may lag physical
            // completion. Never use these estimates for scheduling or admission.
            target_us[slot]=launch_us+int64_t(accepted*step*1000000ULL/options.sample_rate_hz);
            margin_metric.observe(target_us[slot]-submitted_us[slot]);
            depth_metric.observe(pending+1);
        }
        queue[write]=Request{slot,bytes};
        write=(write+1)%queue.size();
        ++pending;
        owned[slot]=true;
    };
    const auto complete=[&](std::chrono::milliseconds timeout) {
        const auto begin=clock::now();
        const auto got=reap(timeout);
        if (got.error==-EAGAIN) return false;
        const auto req=queue[read];
        if (got.error || got.slot!=req.slot || got.bytes!=req.bytes)
            throw std::runtime_error("ordered TX DMA completion mismatch: slot="+
                std::to_string(got.slot)+" length="+std::to_string(got.bytes)+
                " error="+std::to_string(got.error));
        report.max_dma_wait_ns=std::max(report.max_dma_wait_ns,uint64_t(
            std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-begin).count()));
        ++report.dma_count;
        if (metrics && req.bytes>=4096) {
            const auto now=monotonic_us();
            wait_metric.observe(now-submitted_us[req.slot]);
            reap_metric.observe(target_us[req.slot]-now);
        }
        owned[req.slot]=false;
        read=(read+1)%queue.size();
        --pending;
        progress_deadline=next_progress_deadline();
        return true;
    };
    if (stop()) return result;
    for (unsigned i=0;i<options.queue_depth;++i) {
        buffers[i]=map(i);
        if (!buffers[i]) throw std::runtime_error("ordered TX ring mapping unavailable");
    }
    bool continued=completion_buffer;
    auto continuation_time=launch;
#ifdef _WIN32
    // At 61.44 MS/s the 32-packet preload covers only 266 us in 2T mode.
    // Allow time for Windows to dispatch the first full DMA before playback.
    continuation_time-=std::chrono::milliseconds(1);
#endif
    while (!stop()) {
        // Legacy transport can block peer reads behind a full TX packet RAM.
        // A Completion buffer permits filling the DMA ring before launch.
        if (accepted && !continued && pending) {
            complete(std::chrono::milliseconds(1));
        } else {
            unsigned slot=0;
            while (slot<eob_slot && owned[slot]) ++slot;
            if (slot==eob_slot) {
                complete(std::chrono::milliseconds(1));
            } else {
                const auto begin=clock::now();
                const unsigned count=accepted ? options.packets_per_dma : std::min(32u,options.packets_per_dma);
                if (!source) {
                    if (accepted+count>UINT32_MAX)
                        throw std::overflow_error("U230 ordered TX packet census would wrap");
                    (void)checked_last_tick(first_tick,accepted+count,step);
                }
                unsigned filled=0;
                for (;filled<count && (source || !stop());++filled) {
                    auto* packet=buffers[slot]+filled*4096;
                    const auto sample=(accepted+filled)*step;
                    if (source) {
                        if (!source(packet+16,4080,sample)) {
                            result.deadline=clock::now()+stop_timeout;
                            break;
                        }
                        if (accepted+filled==UINT32_MAX)
                            throw std::overflow_error("U230 ordered TX packet census would wrap");
                        (void)checked_last_tick(first_tick,accepted+filled+1,step);
                    } else {
                        produce(packet+16,4080,sample);
                    }
                    encode_iq_header(packet,true,{4096,0,uint16_t(accepted+filled),first_tick+sample});
                }
                report.max_fill_ns=std::max(report.max_fill_ns,uint64_t(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-begin).count()));
                if (source && !filled) break;
                if (accepted && !continued) {
                    while (source || !stop()) {
                        const auto remaining=continuation_time-clock::now();
                        if (remaining<=clock::duration::zero()) break;
                        if (source) check_deadline();
#ifdef _WIN32
                        // A short sleep can still consume a scheduler tick.
                        // Keep the final wait below that granularity in user space.
                        constexpr auto spin_window=std::chrono::milliseconds(20);
                        if (remaining>spin_window)
                            std::this_thread::sleep_for(remaining-spin_window);
#else
                        if (remaining>std::chrono::microseconds(200))
                            std::this_thread::sleep_for(std::chrono::microseconds(50));
#endif
                    }
                    continued=true;
                    progress_deadline=next_progress_deadline();
                }
                if (!source && stop()) break;
                if (source) check_deadline();
                if (!accepted) start();
                if (source) check_deadline();
                // START may take long enough for the stop signal to arrive.
                if (!source && stop()) {
                    if (accepted) break;
                    result.unstarted=stop_unstarted(result.deadline,false);
                    if (!result.unstarted)
                        throw std::runtime_error("U230 empty TX did not acknowledge stop");
                    return result;
                }
                post(slot,filled*4096);
                accepted+=filled;
            }
        }
        if (clock::now()>=progress_deadline)
            throw std::system_error(ETIMEDOUT,std::generic_category(),"U230 ordered TX DMA stalled");
    }
    if (!accepted) return result;
    if (!source && stop_unstarted(result.deadline,true)) {
        result.unstarted=true;
        return result;
    }
    check_deadline();
    // No REAP is a prerequisite to EOB. Its dedicated slot cannot be owned
    // by an IQ request. The same generation sees it after all accepted data.
    auto* eob=buffers[eob_slot];
    iq_store_le(eob,16,4);
    iq_store_le(eob+4,uint16_t(accepted),2);
    iq_store_le(eob+6,0x55e4,2);
    iq_store_le(eob+8,0,8);
    post(eob_slot,16);
    while (pending) {
        check_deadline();
        complete(std::chrono::milliseconds(1));
    }
    check_deadline();
    report.packets=accepted;
    report.bytes=accepted*4096;
    report.samples_per_channel=accepted*step;
    report.first_tick=first_tick;
    report.last_tick=checked_last_tick(first_tick,accepted,step);
    return result;
}
}}}
