#pragma once
#include "u230_latency.hpp"

#include "sdr/api/U230RxStream.hpp"
#include "u230_iq_protocol.hpp"
#include "u230_channel_mode.hpp"
#include "u230_rx_batch.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace sdr { namespace driver { namespace u230 {

enum class RxProfile { normal, r1_probe, r1_stream };
inline void validate_rx_stream_options(const api::U230RxStreamOptions& options, bool open_ended = false,
                                       RxProfile profile = RxProfile::normal)
{
    const bool r1_start = options.timed_start
        ? options.start_tick != 0 && !(options.start_tick & 1)
        : profile == RxProfile::r1_stream;
    const bool rate_ok = profile == RxProfile::normal
        ? options.sample_rate_hz && options.sample_rate_hz <= 61440000
        : options.channel_mask == 1 && valid_r1_rate(options.sample_rate_hz) && r1_start &&
          (profile != RxProfile::r1_probe || (!open_ended && options.sample_rate_hz == r1_max_hz));
    if ((options.packet_count == 0) != open_ended || !options.packets_per_dma || options.packets_per_dma > 1024 ||
        options.queue_depth < 2 || options.queue_depth > 64 ||
        !valid_channel_mask(options.channel_mask) ||
        !rate_ok ||
        uint64_t(options.packets_per_dma)*4096*options.queue_depth > 64*1024*1024)
        throw std::invalid_argument("invalid U230 continuous RX configuration");
}

// Each slot is DMA-owned from submit until reap, then consumer-owned until its
// callback returns. Requests for distinct slots are posted before ARM. Hardware
// can advance across completions without waiting for this thread or an IRQ.
struct QueuedRxCompletion {
    unsigned slot, bytes;
    int error;
};
template<class Map, class Submit, class Reap, class Start>
api::U230RxStreamReport run_rx_queued_pump(
    const api::U230RxStreamOptions& options, Map map, Submit submit, Reap reap,
    Start start, const api::U230RxPacketConsumer& consume,
    const std::function<bool()>& should_stop = {}, const std::function<void()>& stop = {},
    RxProfile profile = RxProfile::normal)
{
    const bool open_ended = bool(should_stop);
    validate_rx_stream_options(options, open_ended, profile);
    const unsigned depth = std::min(options.queue_depth, uint32_t(16));
    const unsigned block_bytes = options.packets_per_dma * 4096;
    struct Expected { unsigned slot, bytes; };
    std::vector<Expected> requests(depth);
    std::vector<const uint8_t*> buffers(depth);
    for (unsigned slot = 0; slot < depth; ++slot) {
        auto* buffer = map(slot);
        if (!buffer) throw std::runtime_error("U230 ring slot mapping unavailable");
        std::memset(buffer, 0, block_bytes); // Establish mappings before ARM.
        buffers[slot] = buffer;
    }
    uint64_t head = 0, tail = 0;
    unsigned pending = 0, remaining = options.packet_count;
    bool stopping = false, end_of_data = false;
    const auto poll_stop = [&] {
        if (open_ended && !stopping && should_stop()) {
            stop();
            stopping = true;
        }
    };
    const auto* live = consume.target<LiveRxConsumer>();
    const bool drop_full = open_ended && live && live->drop_full;
    RxBatch batch(options, consume);
    const auto post = [&](unsigned slot) {
        const unsigned packets = open_ended ? batch.next() : std::min(remaining, options.packets_per_dma);
        const unsigned bytes = packets * 4096;
        submit(slot, bytes);
        requests[head++ % depth] = {slot, bytes};
        ++pending;
        if (!open_ended) remaining -= packets;
    };
    for (unsigned slot = 0; slot < depth && (open_ended || remaining); ++slot) post(slot);
    start();
    api::U230RxStreamReport report;
    using clock = std::chrono::steady_clock;
    const unsigned channels = channel_count(options.channel_mask);
    const bool metrics=latency_enabled();
    SessionMetric depth_metric("rx_pending_slots"), gap_metric("rx_reap_gap_us");
    SessionMetric frame_tail("rx_frame_tail_samples");
    const unsigned frame_samples = metrics && open_ended && options.timed_start &&
        options.sample_rate_hz % 1000 == 0 ? options.sample_rate_hz / 1000 : 0;
    int64_t last_reap=0;
    uint64_t source_gaps=0, missing_ticks=0, canceled=0;
    uint64_t largest_skip=0, resume_tick=0;
    int64_t resume_reap_us=0;
    report.software_queue_high_water = pending;
    while (pending) {
        poll_stop();
        const auto completion = reap();
        if (open_ended && !stopping && completion.error == -EAGAIN) continue;
        if (metrics) {
            rx_reap_us=monotonic_us();
            if (last_reap) gap_metric.observe(rx_reap_us-last_reap);
            last_reap=rx_reap_us;
            depth_metric.observe(pending);
        }
        const auto expected = requests[tail++ % depth];
        --pending;
        const bool unused = stopping && completion.error == -ECANCELED && !completion.bytes;
        const bool valid_payload = !completion.error && (stopping ?
            !end_of_data && completion.bytes <= expected.bytes && completion.bytes % 4096 == 0 :
            completion.bytes == expected.bytes);
        if (completion.slot != expected.slot || (!unused && !valid_payload))
            throw std::runtime_error("U230 queued RX failed/short/out-of-order DMA; ownership retained; completed=" +
                std::to_string(report.dma_count) + " packets=" + std::to_string(report.packets) +
                " error=" + std::to_string(completion.error) + " slot=" + std::to_string(completion.slot) +
                " expected_slot=" + std::to_string(expected.slot) + " bytes=" + std::to_string(completion.bytes) +
                " expected_bytes=" + std::to_string(expected.bytes) +
                " max_consumer_ns=" + std::to_string(report.max_reissue_gap_ns));
        if (unused || completion.bytes < expected.bytes) end_of_data = true;
        if (unused) ++canceled;
        if (unused || !completion.bytes) continue;
        const auto* data = buffers[completion.slot];
        const auto begin = clock::now();
        for (unsigned offset = 0; offset < completion.bytes; offset += 4096) {
            const auto header = decode_iq_header(data + offset, 4096, false, drop_full);
            if (header.length != 4096 || header.seq != uint16_t(report.packets))
                throw std::runtime_error("U230 RX packet length/sequence discontinuity");
            if (!report.packets) {
                report.first_tick = header.timestamp;
                if (options.timed_start && header.timestamp != options.start_tick)
                    throw std::runtime_error("U230 timed RX first sample differs from requested source tick: expected=" +
                        std::to_string(options.start_tick) + " actual=" + std::to_string(header.timestamp));
                if (!open_ended)
                    (void)checked_last_tick(report.first_tick,options.packet_count,ticks_per_packet(options.channel_mask));
            }
            // The packet sequence counts committed packets, not missing
            // source ticks. A marked restart must skip at least one tick;
            // neither a timestamp wrap nor a split R1 pair is a valid gap.
            const bool gap = header.sid == rx_gap_sid;
            const uint64_t expected_tick = report.packets ? report.last_tick + 1 : report.first_tick;
            if ((report.packets && !expected_tick) ||
                (gap ? (!report.packets || header.timestamp <= expected_tick ||
                        (profile == RxProfile::r1_stream && ((header.timestamp - expected_tick) & 1)))
                     : header.timestamp != expected_tick))
                throw std::runtime_error("U230 RX sample timestamp discontinuity");
            // Count validated FPGA markers before the application queue can
            // discard packets. No logging or clock read on the hot path.
            if (gap && metrics) {
                const auto skip = header.timestamp - expected_tick;
                ++source_gaps;
                missing_ticks += skip;
                if (skip > largest_skip) {
                    largest_skip = skip;
                    resume_tick = header.timestamp;
                    resume_reap_us = rx_reap_us;
                }
            }
            ++report.packets;
            report.samples_per_channel += 1020 / channels;
            report.last_tick = checked_last_tick(header.timestamp,1,1020/channels);
            report.bytes += 4096;
        }
        // Count samples after each 1 ms boundary covered by this DMA.
        // Use validated FPGA ticks, independent of scheduler and clock drift.
        if (!stopping && frame_samples >= 1020 / channels) {
            const auto samples = uint64_t(completion.bytes / 4096) * (1020 / channels);
            for (auto tail = report.samples_per_channel % frame_samples; tail < samples; tail += frame_samples)
                frame_tail.observe(tail);
        }
        if (consume) consume(data, completion.bytes);
        ++report.dma_count;
        // This measures consumer service time before replenishing one slot.
        // Other preposted slots remain available throughout this interval.
        const auto service_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now()-begin).count());
        report.max_reissue_gap_ns = std::max(report.max_reissue_gap_ns, service_ns);
        report.software_queue_high_water = std::max(report.software_queue_high_water, uint32_t(pending+1));
        poll_stop();
        if (!stopping && (open_ended || remaining)) post(completion.slot);
    }
    if (metrics)
        std::fprintf(stderr, "U230_RX_DMA_SUMMARY fpga_gaps=%llu missing_ticks=%llu "
                     "largest_skip=%llu resume_tick=%llu resume_reap_us=%lld stop_canceled=%llu\n",
                     (unsigned long long)source_gaps, (unsigned long long)missing_ticks,
                     (unsigned long long)largest_skip, (unsigned long long)resume_tick,
                     (long long)resume_reap_us, (unsigned long long)canceled);
    return report;
}

// 一个 DMA 生产者 + 一个包消费者。每个软件槽的所有权通过 release/acquire 交接。
// DMA 只写驱动映射，完成后复制到空槽；消费者释放之前，该槽绝不复用。
// 软件队列满时明确失败；不等待一个未知时长，也不静默丢弃数据来维持平均吞吐。
template<class DMA, class Start>
api::U230RxStreamReport run_rx_dma_pump(
    const api::U230RxStreamOptions& options, void* mapped, DMA dma, Start start,
    const api::U230RxPacketConsumer& consume)
{
    validate_rx_stream_options(options);
    if (!mapped) throw std::invalid_argument("null U230 DMA mapping");
    using clock = std::chrono::steady_clock;
    const auto ns = [](clock::duration value) {
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(value).count());
    };
    const uint32_t block_bytes = options.packets_per_dma*4096;
    struct Slot { std::vector<uint8_t> data; uint32_t bytes = 0; };
    std::vector<Slot> slots(options.queue_depth);
    for (auto& slot : slots) slot.data.resize(block_bytes);
    std::memset(mapped, 0, block_bytes); // ARM 前建立映射页；流中不做首次触页或队列分配。
    std::atomic<uint64_t> head{0}, tail{0};
    std::atomic<bool> producer_done{false}, consumer_ready{false}, consumer_failed{false};
    std::exception_ptr consumer_error, producer_error;
    api::U230RxStreamReport report;
    std::thread consumer([&] {
        consumer_ready.store(true, std::memory_order_release);
        try {
            const unsigned channels = channel_count(options.channel_mask);
            uint64_t consumed = 0;
            for (;;) {
                const auto end = head.load(std::memory_order_acquire);
                if (consumed == end) {
                    // 在 done 之后再次获取 head，避免最后一个槽与 done 同时发布时提前退出。
                    if (producer_done.load(std::memory_order_acquire) &&
                        consumed == head.load(std::memory_order_acquire)) break;
                    std::this_thread::yield();
                    continue;
                }
                auto& slot = slots[consumed % slots.size()];
                for (uint32_t offset = 0; offset < slot.bytes; offset += 4096) {
                    const auto header = decode_iq_header(slot.data.data()+offset, 4096, false);
                    if (header.length != 4096 || header.seq != uint16_t(report.packets))
                        throw std::runtime_error("U230 RX packet length/sequence discontinuity");
                    if (report.packets == 0) {
                        report.first_tick = header.timestamp;
                        if (options.timed_start && header.timestamp != options.start_tick)
                            throw std::runtime_error("U230 timed RX first sample differs from requested source tick: expected=" +
                        std::to_string(options.start_tick) + " actual=" + std::to_string(header.timestamp));
                        (void)checked_last_tick(report.first_tick,options.packet_count,ticks_per_packet(options.channel_mask));
                    }
                    if (header.timestamp != report.first_tick + report.samples_per_channel)
                        throw std::runtime_error("U230 RX sample timestamp discontinuity");
                    ++report.packets;
                    report.samples_per_channel += 1020/channels;
                    report.last_tick = checked_last_tick(header.timestamp,1,1020/channels);
                    report.bytes += 4096;
                }
                if (consume) consume(slot.data.data(), slot.bytes);
                ++consumed;
                tail.store(consumed, std::memory_order_release);
            }
        } catch (...) {
            consumer_error = std::current_exception();
            consumer_failed.store(true, std::memory_order_release);
        }
    });
    while (!consumer_ready.load(std::memory_order_acquire)) std::this_thread::yield();
    uint64_t dma_count = 0, max_gap = 0, max_copy = 0;
    uint32_t high_water = 0;
    try {
        start(); // 此前内存/消费者已就绪。start 失败不提交 DMA。
        uint32_t remaining = options.packet_count;
        clock::time_point previous_completion{};
        while (remaining) {
            if (consumer_failed.load(std::memory_order_acquire)) std::rethrow_exception(consumer_error);
            const auto produced = head.load(std::memory_order_relaxed);
            const auto consumed = tail.load(std::memory_order_acquire);
            if (produced-consumed == slots.size())
                throw std::runtime_error("U230 RX software queue full: consumer exceeded service budget");
            auto& slot = slots[produced % slots.size()];
            const uint32_t packet_count = std::min(remaining, options.packets_per_dma);
            const uint32_t bytes = packet_count*4096;
            const auto entry = clock::now();
            if (dma_count) max_gap = std::max(max_gap, ns(entry-previous_completion));
            // 失败后不再次调用 DMA，不复制不确定的映射内容；上层隔离整个 IQ 会话。
            if (dma(bytes) != int(bytes)) throw std::runtime_error("U230 RX DMA failed/short; ownership requires inspection");
            previous_completion = clock::now();
            ++dma_count;
            std::memcpy(slot.data.data(), mapped, bytes);
            max_copy = std::max(max_copy, ns(clock::now()-previous_completion));
            slot.bytes = bytes;
            high_water = std::max(high_water, uint32_t(produced+1-consumed));
            head.store(produced+1, std::memory_order_release);
            remaining -= packet_count;
        }
    } catch (...) { producer_error = std::current_exception(); }
    producer_done.store(true, std::memory_order_release);
    consumer.join();
    if (producer_error) std::rethrow_exception(producer_error);
    if (consumer_failed.load(std::memory_order_acquire)) std::rethrow_exception(consumer_error);
    report.dma_count = dma_count;
    report.max_reissue_gap_ns = max_gap;
    report.max_copy_ns = max_copy;
    report.software_queue_high_water = high_water;
    return report;
}
}}} // namespace sdr::driver::u230
