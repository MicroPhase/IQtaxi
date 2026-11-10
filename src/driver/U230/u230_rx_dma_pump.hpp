#pragma once
#include "sdr/api/U230RxStream.hpp"
#include "u230_iq_protocol.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <thread>
#include <vector>

namespace sdr { namespace driver { namespace u230 {

inline void validate_rx_stream_options(const api::U230RxStreamOptions& options)
{
    if (!options.packet_count || !options.packets_per_dma || options.packets_per_dma > 1024 ||
        options.queue_depth < 2 || options.queue_depth > 64 ||
        (options.channel_mask != 1 && options.channel_mask != 3) ||
        !options.sample_rate_hz || options.sample_rate_hz > 61440000 ||
        uint64_t(options.packets_per_dma)*4096*options.queue_depth > 64*1024*1024)
        throw std::invalid_argument("invalid U230 continuous RX configuration");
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
            const unsigned channels = options.channel_mask == 3 ? 2 : 1;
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
                    if (report.packets == 0) report.first_tick = header.timestamp;
                    if (header.timestamp != report.first_tick + report.samples_per_channel)
                        throw std::runtime_error("U230 RX sample timestamp discontinuity");
                    ++report.packets;
                    report.samples_per_channel += 1020/channels;
                    report.last_tick = header.timestamp + 1020/channels - 1;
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
