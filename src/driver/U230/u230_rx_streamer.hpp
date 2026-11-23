#pragma once

#include "sdr/api/Device.hpp"
#include "sdr/api/U230RxStream.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>

namespace sdr { namespace driver {

class u230_rx_streamer final : public api::rx_streamer {
public:
    using Signal = std::function<void()>;
    using Run = std::function<void(const api::U230RxStreamOptions&,
        const std::function<bool()>&, const api::U230RxPacketConsumer&, const Signal&)>;

    // 4096 packets cover about 34 ms of host scheduling latency at 2R/61.44 MS/s.
    u230_rx_streamer(Run run, std::function<uint32_t()> rate, bool mask2, size_t capacity = 4096);
    ~u230_rx_streamer() override;

    size_t get_num_channels() const override;
    size_t get_request_num_samps() const override;
    void set_rx_enable_chan(uint8_t mask) const override;
    void set_sample_format(uint32_t format) override;
    void _start() override;
    void _stop() override;
    size_t recv_from_fifo_ticks(void* const*, size_t, int&, uint64_t&, long) override;
    size_t recv_from_fifo(void* const*, size_t, int&, long long&, long) override;

    void set_stream_rx_start() override { _start(); }
    void set_stream_rx_stop() override { _stop(); }
    void set_rx_mode(uint8_t mode) override;
    void set_rx_mode_exit() override { _stop(); }
    void set_max_sample_nums_per_packet(uint32_t) override;
    void set_rx_sample_nums_per_packet(uint32_t count) override { set_max_sample_nums_per_packet(count); }
    size_t set_recv_param(uint8_t, size_t, uint64_t&, uint8_t, uint8_t) override;
    size_t recv(const buffs_type&, size_t, uint64_t&, uint32_t) override;
    size_t recv_fifo(const buffs_type&, size_t) override;
    void rx_thread_func(uint32_t) override;
    void enable_xfft(size_t) override;
    void set_sampleRate(size_t) override;

private:
    struct Packet {
        std::array<uint8_t,4096> bytes;
        bool gap = false;
    };
    void enqueue(const uint8_t*, size_t);
    void require_idle() const;
    size_t read(void* const*, size_t, int&, uint64_t&, long, uint32_t*,
                const uint32_t* format = nullptr);
    unsigned channels() const { return _mask == 3 ? 2 : 1; }

    Run _run;
    std::function<uint32_t()> _get_rate;
    const bool _mask2;
    std::vector<Packet> _queue;
    std::mutex _lifecycle;
    mutable std::mutex _mutex;
    std::condition_variable _changed;
    std::thread _worker;
    std::atomic<bool> _stop_requested{false};
    bool _busy = false, _active = false, _armed = false, _gap = false;
    size_t _head = 0, _size = 0, _offset = 0;
    uint64_t _generation = 0;
    std::exception_ptr _error;
    mutable uint8_t _mask = 1;
    uint32_t _format = MICRORF_FORMAT_INT16, _rate = 0;
};

}} // namespace sdr::driver
