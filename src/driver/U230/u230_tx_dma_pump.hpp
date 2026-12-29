#pragma once
#include "u230_latency.hpp"
#include "u230_live_tx_source.hpp"

#include "sdr/api/U230TxStream.hpp"
#include "u230_iq_protocol.hpp"
#include "u230_channel_mode.hpp"
#include <algorithm>
#include <chrono>
#include <functional>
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

// One worker, monotonic host clock. A packet can be queued before pull()
// starts, so queue age and pull duration are not additive.
struct TxBatchTiming {
    int64_t first_ready_us = 0, wait_us = 0, age_us = 0;
    int64_t lock_us = 0, publish_us = 0;
    TxPullTiming handoff{};
    unsigned partial = 0, packets = 0;
    void take(const TxPullTiming& t) {
        if (!packets || (t.waited && (!handoff.waited || t.dispatch_us() > handoff.dispatch_us())))
            handoff = t;
        lock_us = std::max(lock_us, t.locked_us - t.entered_us);
        publish_us = std::max(publish_us, t.published_us - t.ready_us);
        if (!packets++) first_ready_us = t.ready_us;
        const auto wait = std::max<int64_t>(0, t.ready_us - t.entered_us);
        if (wait > wait_us) {
            wait_us = wait;
            partial = t.partial;
        }
        age_us = std::max(age_us, t.taken_us - t.ready_us);
    }
    void print(uint64_t tick, int64_t submitted_us) const {
        if (packets)
            std::fprintf(stderr,"U230_TX_BATCH tick=%llu packets=%u partial=%u wait_us=%lld "
                         "age_us=%lld ready_to_submit_us=%lld\n",
                         (unsigned long long)tick, packets, partial, (long long)wait_us,
                         (long long)age_us, (long long)(submitted_us-first_ready_us));
        if (packets && handoff.published_us)
            std::fprintf(stderr,"U230_TX_HANDOFF tick=%llu waited=%d entered_us=%lld locked_us=%lld "
                         "ready_us=%lld published_us=%lld taken_us=%lld dispatch_us=%lld "
                         "max_lock_us=%lld max_publish_us=%lld\n",
                         (unsigned long long)tick, int(handoff.waited),
                         (long long)handoff.entered_us, (long long)handoff.locked_us,
                         (long long)handoff.ready_us, (long long)handoff.published_us,
                         (long long)handoff.taken_us, (long long)handoff.dispatch_us(),
                         (long long)lock_us, (long long)publish_us);
    }
};

// One writer, no allocations on the DMA path. Retained across pump unwind
// until the control layer reads the player's first-fault snapshot.
class TxHistory {
    struct Entry {
        uint64_t tick, samples;
        int64_t submit_us, end_us, gap_us, reaped_us;
        TxBatchTiming batch;
    };
    std::vector<Entry> ring;
    std::array<size_t,16> slots{};
    size_t next = 0, count = 0;
public:
    explicit TxHistory(size_t capacity) : ring(capacity) {}
    bool enabled() const { return !ring.empty(); }
    void reset() { next = count = 0; }
    void post(unsigned slot, uint64_t tick, uint64_t samples, int64_t submit_us,
              int64_t end_us, int64_t gap_us, const TxBatchTiming& batch)
    {
        slots[slot] = next;
        ring[next] = {tick, samples, submit_us, end_us, gap_us, 0, batch};
        if (++next == ring.size()) next = 0;
        if (count < ring.size()) ++count;
    }
    // Ordered completions, no slot reuse before REAP, more entries than slots.
    void reap(unsigned slot, int64_t now) { ring[slots[slot]].reaped_us = now; }
    const Entry* find(uint64_t tick) const
    {
        size_t index = next;
        for (size_t n=0; n<count; ++n) {
            if (!index) index = ring.size();
            const auto& e = ring[--index];
            if (tick >= e.tick) return tick-e.tick < e.samples ? &e : nullptr;
        }
        return nullptr;
    }
    void print(const char* role, uint64_t tick) const
    {
        const auto* e = find(tick);
        if (!e) {
            std::fprintf(stderr,"U230_TX_FAULT_DMA role=%s tick=%llu match=0\n",
                         role,(unsigned long long)tick);
            return;
        }
        std::fprintf(stderr,"U230_TX_FAULT_DMA role=%s tick=%llu match=1 first=%llu samples=%llu "
                     "gap_us=%lld end_us=%lld submit_us=%lld reaped_us=%lld\n",
                     role,(unsigned long long)tick,(unsigned long long)e->tick,(unsigned long long)e->samples,
                     (long long)e->gap_us,(long long)e->end_us,(long long)(e->end_us-e->submit_us),
                     (long long)e->reaped_us);
        e->batch.print(e->tick,e->end_us);
    }
};

// Elapsed host times between consecutive successful IQ submissions.
// Includes the preload transition, excludes EOB. The target tick is an identifier, not a host
// clock estimate. pre_fill includes any wait for a reusable DMA slot.
struct TxSubmitIntervals {
    struct Sample {
        uint64_t tick;
        int64_t end_us, pre_fill_us, fill_us, pre_submit_us, submit_us;
    };
    Sample worst{};
    Sample worst_running{};
    int64_t running_max_us = 0;
    TxBatchTiming running_batch{};
    TxBatchTiming worst_batch{};
    Latency gap;
    int64_t previous_us = 0;
    bool started = false;

    void record(int64_t begin, int64_t filled, int64_t submit, int64_t end, uint64_t tick)
    {
        if (started) {
            const auto duration = end - previous_us;
            if (duration > gap.high)
                worst = {tick, end, begin - previous_us, filled - begin, submit - filled, end - submit};
            gap.observe(duration);
        }
        started = true;
        previous_us = end;
    }

    ~TxSubmitIntervals()
    {
        if (!gap.n) return;
        if (running_max_us) {
            const auto& r = worst_running;
            std::fprintf(stderr, "U230_TX_RUN_MAX_GAP tick=%llu end_us=%lld gap_us=%lld "
                         "pre_fill_us=%lld fill_us=%lld pre_submit_us=%lld submit_us=%lld "
                         "max_lock_us=%lld wait_ready_us=%lld\n",
                         (unsigned long long)r.tick, (long long)r.end_us, (long long)running_max_us,
                         (long long)r.pre_fill_us, (long long)r.fill_us, (long long)r.pre_submit_us,
                         (long long)r.submit_us, (long long)running_batch.lock_us, (long long)running_batch.wait_us);
        }
        worst_batch.print(worst.tick,worst.end_us);
        gap.print("tx_submit_gap_us");
        std::fprintf(stderr, "U230_TX_MAX_GAP tick=%llu end_us=%lld pre_fill_us=%lld fill_us=%lld "
                             "pre_submit_us=%lld submit_us=%lld\n",
                     (unsigned long long)worst.tick, (long long)worst.end_us,
                     (long long)worst.pre_fill_us, (long long)worst.fill_us,
                     (long long)worst.pre_submit_us, (long long)worst.submit_us);
    }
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
        bool completion_buffer = false, const api::U230TxPacketSource& source = {},
        const std::function<uint32_t()>& player_status = {}, TxHistory* history = nullptr,
        bool monitor = false, unsigned preload_packets = 0,
        const std::function<TxClockSample()>& refresh_launch = {})
{
    using clock = std::chrono::steady_clock;
    struct Request { unsigned slot, bytes; };
    if (options.packet_count || options.queue_depth<2 || options.queue_depth>16 ||
        !options.packets_per_dma || options.packets_per_dma>1024 || (!source && (!should_stop || !produce)) ||
        (source && (should_stop || produce)))
        throw std::invalid_argument("invalid ordered U230 TX pump options");
    const auto step=ticks_per_packet(options.channel_mask);
    const unsigned eob_slot=options.queue_depth-1;
    const auto* live = source.target<LiveTxSource>();
    const bool bulk = live && live->take_ready && live->policy!=TxPolicy::legacy;
    const bool adaptive = bulk && live->policy==TxPolicy::feedback && monitor && player_status;
    TxWatermark water(options.packets_per_dma);
    std::array<TxPullTiming,32> timings{};
    SessionMetric low_water("tx_low_water_permille"), occupancy("tx_fpga_slots"), limits("tx_batch_limit");
    std::array<uint8_t*,16> buffers{};
    std::array<Request,16> queue{};
    std::array<bool,16> owned{};
    unsigned read=0, write=0, pending=0;
    uint64_t accepted=0;
    const bool metrics=latency_enabled();
    TxSubmitIntervals intervals;
    // Split at 10 ms of sample time (one LTE frame), without another clock
    // read. Keep the original whole-session statistics for comparability.
    SessionMetric startup_ready("tx_start_ready_to_submit_us"),
                  running_ready("tx_run_ready_to_submit_us"), running_gap("tx_run_submit_gap_us");
    const uint64_t startup_samples = (uint64_t(options.sample_rate_hz)+99)/100;
    TxBatchTiming batch, window_batch;
    int64_t window_end_us = 0;
    SessionMetric wait_ready("tx_wait_ready_us"), queue_age("tx_queue_age_us"),
        lock_time("tx_lock_us"), publish_time("tx_publish_us"), dispatch("tx_wake_to_take_us"),
        ready_submit("tx_first_ready_to_submit_us"), dma_packets("tx_dma_packets"),
        submit_call("tx_dma_submit_us");
    // A DMA completion alone does not prove the DAC player is still running.
    // Opt in only on diagnostic runs. Read after posting IQ, never in the
    // launch handshake, EOB drain, or STOP. No catch-up bursts after stalls.
    constexpr auto probe_period = std::chrono::milliseconds(100);
    auto next_probe = launch + probe_period;
    SessionMetric probe_latency("tx_player_probe_us");
    int64_t window_gap_us = 0;
    uint64_t window_tick = 0;
    SessionMetric depth_metric("tx_pending_slots"), wait_metric("tx_submit_to_reap_us"),
        margin_metric("tx_est_submit_margin_us"), reap_metric("tx_est_reap_margin_us");
    std::array<int64_t,16> submitted_us{}, target_us{};
    auto launch_us=std::chrono::duration_cast<std::chrono::microseconds>(launch.time_since_epoch()).count();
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
    const auto post=[&](unsigned slot,unsigned bytes,int64_t begin_us,int64_t filled_us) {
        const auto submit_us = metrics && bytes>=4096 ? monotonic_us() : 0;
        submit(slot,bytes);
        if (metrics && bytes>=4096) {
            submitted_us[slot]=monotonic_us();
            submit_call.observe(submitted_us[slot]-submit_us);
            if (batch.packets) {
                wait_ready.observe(batch.wait_us);
                lock_time.observe(batch.lock_us);
                publish_time.observe(batch.publish_us);
                if (batch.handoff.waited) dispatch.observe(batch.handoff.dispatch_us());
                queue_age.observe(batch.age_us);
                const auto delay = submitted_us[slot]-batch.first_ready_us;
                ready_submit.observe(delay);
                if (accepted*step < startup_samples) {
                    startup_ready.observe(delay);
                } else {
                    if (running_ready.n) {
                        const auto dt = submitted_us[slot] - intervals.previous_us;
                        running_gap.observe(dt);
                        if (dt > intervals.running_max_us) {
                            intervals.running_max_us = dt;
                            intervals.worst_running = {first_tick + accepted*step, submitted_us[slot],
                                begin_us-intervals.previous_us, filled_us-begin_us,
                                submit_us-filled_us, submitted_us[slot]-submit_us};
                            intervals.running_batch = batch;
                        }
                    }
                    running_ready.observe(delay);
                }
                dma_packets.observe(batch.packets);
                if (intervals.started && submitted_us[slot]-intervals.previous_us > intervals.gap.high)
                    intervals.worst_batch = batch;
            }
            if (player_status && intervals.started && submitted_us[slot]-intervals.previous_us > window_gap_us) {
                window_gap_us = submitted_us[slot]-intervals.previous_us;
                window_tick = first_tick + accepted*step;
                window_batch = batch;
                window_end_us = submitted_us[slot];
            }
            if (history)
                history->post(slot,first_tick + accepted*step,(bytes/4096)*step,submit_us,
                              submitted_us[slot],intervals.started ? submitted_us[slot]-intervals.previous_us : 0,batch);
            intervals.record(begin_us, filled_us, submit_us, submitted_us[slot], first_tick + accepted*step);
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
            if (history) history->reap(req.slot,now);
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
    // On unbuffered PCIe, an H2C stalled by full packet RAM can block
    // control reads. Bound *all* pre-launch IQ, including reaped requests.
    // Reserve one metadata slot for an early EOB. Never wait to fill credit.
    if (!source || completion_buffer || preload_packets>31 ||
        options.packets_per_dma>preload_packets) preload_packets=0;
    unsigned early_packets=0;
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
                const auto idle_before = live && live->idle_us ? *live->idle_us : 0;
                unsigned count=accepted ? options.packets_per_dma : std::min(32u,options.packets_per_dma);
                // Keep the same startup and first post-launch request as TX3.
                // Only widen subsequent transfers; never increase preload credit.
                if (!continued && preload_packets && live && live->preload_limit)
                    count=std::min(count,live->preload_limit);
                if (!source) {
                    if (accepted+count>UINT32_MAX)
                        throw std::overflow_error("U230 ordered TX packet census would wrap");
                    (void)checked_last_tick(first_tick,accepted+count,step);
                }
                unsigned filled=0;
                batch = {};
                if (accepted && bulk) {
                    const unsigned cap = std::min<unsigned>(timings.size(),adaptive ? std::min(water.limit,count) : count);
                    filled=live->take_ready(live->stream,buffers[slot]+16,cap,timings.data());
                    if (filled>cap || accepted+filled>UINT32_MAX)
                        throw std::overflow_error("invalid ordered TX batch or census wrap");
                    if (!filled) result.deadline=clock::now()+stop_timeout;
                    else (void)checked_last_tick(first_tick,accepted+filled,step);
                    for (unsigned i=0;i<filled;++i) {
                        if (metrics) batch.take(timings[i]);
                        encode_iq_header(buffers[slot]+4096*i,true,
                            {4096,0,uint16_t(accepted+i),first_tick+(accepted+i)*step});
                    }
                } else for (;filled<count && (source || !stop());++filled) {
                    // Preserve the first preload. Later, do not hold complete
                    // packets across a producer gap. An empty open queue is
                    // neither EOB nor permission to pad the partial payload.
                    if (filled && live && live->empty_open && (live->idle_us || (accepted && live->submit_ready)))
                        break;
                    auto* packet=buffers[slot]+filled*4096;
                    const auto sample=(accepted+filled)*step;
                    if (source) {
                        if (!source(packet+16,4080,sample)) {
                            result.deadline=clock::now()+stop_timeout;
                            break;
                        }
                        if (metrics && live && live->timing.ready_us) batch.take(live->timing);
                        if (accepted+filled==UINT32_MAX)
                            throw std::overflow_error("U230 ordered TX packet census would wrap");
                        (void)checked_last_tick(first_tick,accepted+filled+1,step);
                    } else {
                        produce(packet+16,4080,sample);
                    }
                    encode_iq_header(packet,true,{4096,0,uint16_t(accepted+filled),first_tick+sample});
                }
                const auto fill_end=clock::now();
                // Intentional application silence must not trip the transport
                // watchdog. Exclude only the time spent waiting for input.
                if (live && live->idle_us)
                    progress_deadline+=std::chrono::microseconds(*live->idle_us-idle_before);
                report.max_fill_ns=std::max(report.max_fill_ns,uint64_t(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(fill_end-begin).count()));
                if (source && !filled) break;
                if (accepted && !continued && (accepted+filled>preload_packets ||
                                               clock::now()>=continuation_time)) {
                    // R1 and full-rate 2T drain 32 packets in 266 us. A long
                    // host-clock extrapolation can exceed that budget. Refresh
                    // once, with the first transfer reaped and no blocked H2C.
                    bool refresh = refresh_launch && source &&
                                   uint64_t(options.sample_rate_hz)*1020 > uint64_t(native_max_hz)*step &&
                                   continuation_time-clock::now()>std::chrono::milliseconds(3);
                    while (source || !stop()) {
                        const auto remaining=continuation_time-clock::now();
                        if (refresh && remaining<=std::chrono::milliseconds(3)) {
                            refresh=false;
                            if (remaining>std::chrono::milliseconds(1)) {
                                const auto clock_sample=refresh_launch();
                                const auto updated=tx_continuation_deadline(
                                    clock_sample,first_tick,options.sample_rate_hz,step);
                                if (metrics)
                                    std::fprintf(stderr,"U230_TX_CONTINUATION shift_us=%lld window_us=%lld\n",
                                      (long long)std::chrono::duration_cast<std::chrono::microseconds>(updated-continuation_time).count(),
                                      (long long)std::chrono::duration_cast<std::chrono::microseconds>(clock_sample.after-clock_sample.before).count());
                                continuation_time=updated;
                                // Metrics use the estimated launch, not the earlier DMA release.
                                const auto midpoint=clock_sample.before+(clock_sample.after-clock_sample.before)/2;
                                const auto estimate=clock_sample.tick>=first_tick ? clock_sample.after :
                                    checked_startup_deadline(midpoint,first_tick-clock_sample.tick,options.sample_rate_hz);
                                launch_us=std::chrono::duration_cast<std::chrono::microseconds>(estimate.time_since_epoch()).count();
                                continue;
                            }
                        }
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
                using std::chrono::duration_cast;
                using std::chrono::microseconds;
                post(slot, filled*4096,
                     metrics ? duration_cast<microseconds>(begin.time_since_epoch()).count() : 0,
                     metrics ? duration_cast<microseconds>(fill_end.time_since_epoch()).count() : 0);
                accepted+=filled;
                if (!continued && preload_packets) early_packets=unsigned(accepted);
                if (player_status && result.deadline==clock::time_point{} && clock::now()>=next_probe) {
                    const auto probe_begin = clock::now();
                    const auto status = player_status();
                    const auto probe_end = clock::now();
                    const auto elapsed = duration_cast<microseconds>(probe_end-probe_begin).count();
                    probe_latency.observe(elapsed);
                    if (status & 0x18u) {
                        if (window_gap_us) window_batch.print(window_tick,window_end_us);
                        std::fprintf(stderr, "U230_TX_PLAYER_FAULT status=0x%x next_tick=%llu pending=%u "
                                     "probe_us=%lld window_gap_us=%lld window_tick=%llu\n",
                                     unsigned(status), (unsigned long long)(first_tick + accepted*step), pending,
                                     (long long)elapsed, (long long)window_gap_us, (unsigned long long)window_tick);
                        throw std::runtime_error("U230 TX parser/player fault during playback");
                    }
                    if (monitor) {
                        const int low=water.observe(elapsed>2000 ? 0 : status,
                            duration_cast<microseconds>(probe_end.time_since_epoch()).count());
                        if (low>=0) low_water.observe(low);
                        occupancy.observe((status>>8)&63u);
                        limits.observe(adaptive ? water.limit : options.packets_per_dma);
                    }
                    window_gap_us = 0;
                    window_tick = 0;
                    next_probe = probe_end + probe_period;
                }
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
    post(eob_slot,16,0,0);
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
    if (metrics && preload_packets)
        std::fprintf(stderr,"U230_TX_PRELOAD budget=%u staged=%u\n",preload_packets,early_packets);
    return result;
}
}}}
