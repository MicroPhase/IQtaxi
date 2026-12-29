#pragma once

#include "sdr/api/U230TxStreamer.hpp"
#include "u230_live_tx_source.hpp"
#include "u230_worker.hpp"
#include <array>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <memory>
#include <optional>
#include <thread>

namespace sdr { namespace driver {

class u230_tx_streamer final : public api::tx_streamer, public api::U230TxStreamer, public api::U230RealtimeTx {
public:
    using Run = std::function<api::U230TxStreamReport(
        const api::U230TxStreamOptions&, const api::U230TxPacketSource&)>;

    // Buffer approximately 34 ms of upstream scheduling jitter at 2T/61.44 MS/s.
    u230_tx_streamer(Run run, std::function<uint32_t()> rate, bool mask2,
                     size_t capacity = 4096, size_t prefill = 2048,
                     std::shared_ptr<std::recursive_mutex> lifecycle = {}, bool r1 = false);
    ~u230_tx_streamer() override;
    void set_channel_mask(uint8_t mask) override;
    api::U230TxStreamReport playback_report() const override;
    void set_start_tick(uint64_t tick) override;
    void enable_realtime_tx() override;
    uint32_t timed_sample_rate_hz() const override;
    size_t get_num_channels() const override;
    bool running() const;
    void start_after_reconfigure();
    uint64_t total_played_samples() const override;
    size_t get_max_num_samps() const override;
    void set_tx_source(uint32_t source) override;
    size_t send(const buffs_type&, size_t, uint64_t&, uint32_t) override;
    size_t send_with_metadata(const buffs_type&, size_t, uint64_t&, uint32_t,
                              const api::tx_packet_metadata&) override;
    size_t send_nonblocking(const buffs_type&, size_t, uint64_t&, uint32_t) override;
    size_t send_for(const buffs_type&, size_t, uint32_t, std::chrono::microseconds) override;
    size_t send_for_with_metadata(const buffs_type&, size_t, uint32_t,
                                  const api::tx_packet_metadata&,
                                  std::chrono::microseconds) override;
    void dds_ctrl(uint32_t) override;
    void set_stream_tx_start() override;
    void set_stream_tx_stop() override;

private:
    void start(bool reconfigure);
    size_t enqueue(const buffs_type&, size_t, uint32_t,
                   std::optional<std::chrono::microseconds> timeout,
                   const api::tx_packet_metadata* metadata = nullptr);
    void flush_partial_locked(unsigned channels, unsigned samples_per_packet);
    void publish_locked(size_t previous_size);
    void run(const api::U230TxStreamOptions&, std::optional<u230::WorkerCpus> setup_cpu = std::nullopt);
    friend struct u230::LiveTxSource;
    bool pull(uint8_t*, size_t, const u230::LiveTxSource&);
    unsigned pull_ready(uint8_t*, unsigned, u230::TxPullTiming*, bool* empty_open);
    u230::TxPolicy _policy = u230::TxPolicy::legacy;
    bool _auto_tx4 = false;
    bool _elastic = false;
    int64_t _idle_us = 0;
    size_t channels() const { return _mask == 3 ? 2 : 1; }

    Run _run;
    std::function<uint32_t()> _get_rate;
    const bool _mask2, _r1;
    const size_t _prefill;
    std::vector<std::array<uint8_t, 4080>> _queue;
    struct PacketTime { int64_t ready, published; };
    std::vector<PacketTime> _packet_times;
    bool _measure = false;
    std::array<uint8_t, 4080> _partial_payload{};
    unsigned _partial_samples = 0;
    std::shared_ptr<std::recursive_mutex> _lifecycle;
    mutable std::mutex _mutex;
    std::condition_variable _data, _space;
    std::thread _worker;
    uint8_t _mask = _r1 ? 1 : 3;
    size_t _head = 0, _size = 0;
    uint64_t _generation = 0, _accepted = 0, _accepted_samples = 0, _settled_samples = 0;
    std::optional<uint64_t> _pending_first_tick, _expected_tick;
    bool _closed = true;
    bool _packing = false; // An application writer owns the unpublished tail.
    bool _realtime = false;
    bool _standby = false;
    std::optional<api::U230TxStreamOptions> _worker_options;
    uint32_t _timed_rate = 0;
    std::optional<api::U230TxStreamReport> _report;
    std::exception_ptr _error;
};

}} // namespace sdr::driver
