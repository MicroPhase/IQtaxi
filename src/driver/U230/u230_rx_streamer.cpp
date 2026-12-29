#include "u230_rx_streamer.hpp"
#include "u230_r1_rate.hpp"
#include "u230_iq_protocol.hpp"
#include "u230_realtime_batch.hpp"
#include "u230_rx_batch.hpp"
#include "u230_worker.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <utility>

#ifdef __SSE2__
#include <emmintrin.h>
#endif

namespace sdr { namespace driver {
namespace {
constexpr size_t packet_size = 4096;
constexpr unsigned rx_full_scale = 2048; // Sign-extended 12-bit ADC samples.

void validate_format(uint32_t format)
{
    if (format != MICRORF_FORMAT_FLOAT32 && format != MICRORF_FORMAT_INT16)
        throw std::invalid_argument("U230 RX supports CS16 and CF32");
}
}

u230_rx_streamer::u230_rx_streamer(Run run, std::function<uint32_t()> rate,
                                 bool mask2, size_t capacity,
                                 std::shared_ptr<std::recursive_mutex> lifecycle, bool r1)
    : _run(std::move(run)), _get_rate(std::move(rate)), _mask2(mask2), _r1(r1), _queue(capacity),
      _lifecycle(lifecycle ? std::move(lifecycle) : std::make_shared<std::recursive_mutex>())
{
    if (!capacity || !_run || !_get_rate) throw std::invalid_argument("invalid U230 RX backend");
}

u230_rx_streamer::~u230_rx_streamer()
{
    try { _stop(); } catch (...) {} // Call _stop explicitly to observe DMA cleanup errors.
}

size_t u230_rx_streamer::get_num_channels() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    return channels();
}

size_t u230_rx_streamer::get_request_num_samps() const { return 1020 / get_num_channels(); }

void u230_rx_streamer::require_idle() const
{
    if (_busy) throw std::logic_error("stop the U230 RX stream before configuring it");
}

void u230_rx_streamer::set_rx_enable_chan(uint8_t mask) const
{
    if (mask < 1 || mask > 3 || (_r1 && mask != 1) || (mask == 2 && !_mask2))
        throw std::invalid_argument("unsupported U230 RX channel mask");
    std::lock_guard<std::mutex> lock(_mutex);
    if (_active && !_error && _mask == mask) return;
    require_idle();
    _mask = mask;
}

void u230_rx_streamer::set_sample_format(uint32_t format)
{
    validate_format(format);
    std::lock_guard<std::mutex> lock(_mutex);
    if (_active && !_error && _format == format) return;
    require_idle();
    _format = format;
}

bool u230_rx_streamer::running() const
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    return _worker.joinable();
}

bool u230_rx_streamer::awaiting_timed_start() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    return _active && _awaiting_timed_start;
}

void u230_rx_streamer::_start() { start(false); }

void u230_rx_streamer::start_at(uint64_t tick) { start(false, tick); }

void u230_rx_streamer::enable_realtime_rx()
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (_active && !_error && _realtime) return;
    require_idle();
    _realtime = true;
}

void u230_rx_streamer::start_after_reconfigure() { start(true); }

void u230_rx_streamer::start(bool discontinuity, std::optional<uint64_t> tick)
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    std::unique_lock<std::mutex> lock(_mutex);
    require_idle();
    const auto rate = _get_rate();
    if (!rate) throw std::logic_error("initialize AD9361 before starting U230 RX");
    api::U230RxStreamOptions options;
    options.packet_count = 0;
    options.channel_mask = _mask;
    options.sample_rate_hz = rate;
    options.timed_start = tick.has_value();
    options.start_tick = tick.value_or(0);
    const bool paired_ticks = _r1 || rate > u230::native_max_hz;
    if (paired_ticks) {
        if (!u230::valid_r1_rate(rate) || _mask != 1 || (options.start_tick & 1u))
            throw std::invalid_argument("U230 R1 RX requires RX1 and an even start tick");
        options.packets_per_dma = u230::r1_rx_batch(rate);
    } else if (_realtime && tick) {
        // Default to a complete subframe. A smaller cap permits incremental delivery.
        const unsigned packet_ticks = 1020 / channels();
        const unsigned divisor = 1000 * packet_ticks;
        options.packets_per_dma = u230::realtime_rx_batch(
            rate, packet_ticks, (rate + divisor - 1) / divisor);
    }
    const char* policy = std::getenv("IQTAXI_U230_RX_CONTINUITY");
    if (policy && std::strcmp(policy,"strict") && std::strcmp(policy,"elastic"))
        throw std::invalid_argument("IQTAXI_U230_RX_CONTINUITY must be strict or elastic");
    const bool drop_full = policy && !std::strcmp(policy,"elastic");
    const bool align = !paired_ticks && _realtime && tick && u230::align_rx_ms();
    // 61.44 MS/s x 2 has the same wire rate as 122.88 MS/s R1.
    // Test R1's 16-packet alignment only on elastic, full-rate Dual.
    // Explicit latency caps and subframe alignment always take priority.
    if (drop_full && !paired_ticks && _realtime && tick && !align &&
        _mask == 3 && rate == u230::native_max_hz &&
        !std::getenv("IQTAXI_U230_RT_RX_MAX_PACKETS") &&
        !std::getenv("IQTAXI_U230_RT_RX_BATCH_US"))
        options.packets_per_dma = u230::r1_rx_batch(2 * rate);
    const auto cpu = _realtime && tick ? u230::realtime_cpu("IQTAXI_U230_RT_RX_CPU") : u230::WorkerCpus{};
    _head = _size = _offset = 0;
    _metrics = u230::latency_enabled();
    _delivery = {};
    _first_delivered = _next_tick = _delivered = _delivery_gaps = 0;
    _dropped_packets = _peak_packets = 0;
    _gap_reported = false;
    _gap = discontinuity;
    _armed = false;
    _awaiting_timed_start = options.timed_start;
    _stop_requested = false;
    _error = nullptr;
    _rate = rate;
    _timebase = {};
    ++_generation;
    _worker = std::thread([this, options, cpu, align, drop_full] {
        try {
            u230::configure_worker("iqtaxi-u230-rx",cpu);
            api::U230RxPacketConsumer consume = [this](const uint8_t* data, size_t bytes) { enqueue(data, bytes); };
            if (align || drop_full) consume = u230::LiveRxConsumer{std::move(consume),align,drop_full};
            _run(options, [this] { return _stop_requested.load(); }, consume,
                 [this](api::U230RxTimebase timebase) {
                     std::lock_guard<std::mutex> lock(_mutex);
                     _timebase = timebase;
                     _armed = true;
                     _changed.notify_all();
                 });
            if (!_stop_requested) throw std::runtime_error("U230 RX worker returned without STOP");
        } catch (...) {
            std::lock_guard<std::mutex> lock(_mutex);
            _error = std::current_exception();
        }
        _changed.notify_all();
    });
    _busy = _active = true;
    _changed.wait(lock, [this] { return _armed || _error; });
    if (_error) {
        auto error = _error;
        _active = false;
        _stop_requested = true;
        lock.unlock();
        _changed.notify_all();
        _worker.join();
        lock.lock();
        _busy = false;
        _error = nullptr;
        std::rethrow_exception(error);
    }
}

void u230_rx_streamer::_stop()
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    std::unique_lock<std::mutex> lock(_mutex);
    if (!_worker.joinable()) return;
    _active = false;
    _stop_requested = true;
    ++_generation;
    lock.unlock();
    _changed.notify_all();
    _worker.join();
    lock.lock();
    _busy = false;
    _delivery.print("rx_reap_to_read_us");
    if (_metrics && (_delivered || _dropped_packets || _delivery_gaps))
        std::fprintf(stderr,"U230_TIME rx_delivered first=%llu useful=%llu gaps=%llu"
            " dropped_packets=%llu dropped_samples=%llu peak_packets=%zu capacity_packets=%zu\n",
            (unsigned long long)_first_delivered, (unsigned long long)_delivered,
            (unsigned long long)_delivery_gaps, (unsigned long long)_dropped_packets,
            (unsigned long long)(_dropped_packets * (1020 / channels())), _peak_packets, _queue.size());
    auto error = std::exchange(_error, nullptr);
    if (error) std::rethrow_exception(error);
}

void u230_rx_streamer::enqueue(const uint8_t* data, size_t bytes)
{
    if (bytes % packet_size) throw std::runtime_error("U230 RX got a partial IQ packet");
    const auto packets = bytes / packet_size;
    std::unique_lock<std::mutex> lock(_mutex);
    for (size_t copied = 0; copied < packets && !_stop_requested;) {
        const auto count = std::min(packets - copied, _queue.size() - _size);
        if (!count) {
            if (_metrics) _dropped_packets += packets - copied;
            _gap = true;
            break;
        }
        size_t tail = (_head + _size) % _queue.size();
        const bool gap = _gap;

        // The DMA worker is the sole producer. Readers only access published
        // slots, and moving the head leaves the unpublished tail unchanged.
        // STOP joins this worker before a new session can reuse the queue.
        lock.unlock();
        for (size_t index = 0; index < count; ++index) {
            auto& packet = _queue[tail];
            std::memcpy(packet.bytes.data(), data + (copied + index) * packet_size, packet_size);
            packet.reaped_us = _metrics ? u230::rx_reap_us : 0;
            // The pump has already validated the SID and actual tick jump.
            packet.gap = (gap && index == 0) || packet.bytes[3] == u230::rx_gap_sid;
            if (++tail == _queue.size()) tail = 0;
        }
        lock.lock();
        if (_stop_requested) break;

        if (_awaiting_timed_start) {
            const char* trace = std::getenv("IQTAXI_U230_TIME_TRACE");
            if (trace && (!std::strcmp(trace,"1") || !std::strcmp(trace,"full")))
                std::fprintf(stderr,"U230_TIME rx_queue first=%llu queued=%zu generation=%llu\n",
                    (unsigned long long)u230::iq_load_le(data+8,8),count,(unsigned long long)_generation);
        }
        _size += count;
        if (_metrics) _peak_packets = std::max(_peak_packets, _size);
        _awaiting_timed_start = false;
        _gap = false;
        copied += count;
        _changed.notify_all();
    }
}

size_t u230_rx_streamer::read(void* const* buffs, size_t count, int& flags, uint64_t& tick,
                            long timeout, uint32_t* rate, const uint32_t* requested_format,
                            api::U230RxMetadata* metadata, bool one_packet)
{
    using namespace std::chrono;
    flags = 0;
    if (!count) return 0;
    if (!buffs || timeout < 0) throw std::invalid_argument("invalid U230 RX read parameters");
    std::unique_lock<std::mutex> lock(_mutex);
    const auto active_channels = channels();
    for (unsigned c = 0; c < active_channels; ++c)
        if (!buffs[c]) throw std::invalid_argument("null U230 RX buffer");
    const auto format = requested_format ? *requested_format : _format;
    validate_format(format);
    const auto generation = _generation;
    const auto was_active = _active;
    _changed.wait_for(lock, microseconds(timeout), [this, generation, was_active] {
        return _generation != generation || (was_active && !_active) || (_active && (_error || _size));
    });
    if (_generation != generation || !_active) return 0;
    if (_error) std::rethrow_exception(_error);
    if (!_size) return 0;
    if (_queue[_head].gap) {
        if (_metrics) {
            ++_delivery_gaps;
            _gap_reported = true;
        }
        _queue[_head].gap = false;
        flags = api::RX_FIFO_FLAG_DISCONTINUITY_BEFORE;
        return 0;
    }
    const auto reaped_us = _queue[_head].reaped_us;
    const auto& first = _queue[_head].bytes;
    tick = u230::iq_load_le(first.data() + 8, 8) + _offset; // Validated by the DMA pump.
    if (rate) *rate = _rate;
    const size_t mtu = 1020 / active_channels;
    count = std::min(count, size_t(4096)); // Bound mutex hold time against the DMA consumer.
    if (metadata) {
        *metadata = {tick, _rate, _timebase, generation};
        if (one_packet) {
            metadata->fragment_offset = _offset;
            count = std::min(count, mtu - _offset);
            metadata->more_fragments = count < mtu - _offset;
        }
    }
    size_t produced = 0;
    while (_size && produced < count && !_queue[_head].gap) {
        const auto take = std::min(mtu - _offset, count - produced);
        const auto* payload = _queue[_head].bytes.data() + 16;
        size_t converted = 0;
#ifdef __SSE2__
        if (active_channels == 1 && format == MICRORF_FORMAT_INT16) {
            // Single-channel RX wire order is already native SC16 on x86.
            // Keep this critical section short while draining a backlog.
            std::memcpy(static_cast<uint8_t*>(buffs[0]) + produced * 4,
                        payload + _offset * 4, take * 4);
            converted = take;
        } else if (active_channels == 1 && format == MICRORF_FORMAT_FLOAT32) {
            // Both 1R masks deliver contiguous I,Q pairs. Sign-extend four
            // samples together, leaving any fragment tail to the scalar loop.
            const auto scale = _mm_set1_ps(1.0f / rx_full_scale);
            auto* output = static_cast<uint8_t*>(buffs[0]) + produced * 8;
            for (; converted + 4 <= take; converted += 4) {
                __m128i samples;
                std::memcpy(&samples, payload + (_offset + converted) * 4, sizeof(samples));
                const auto sign = _mm_srai_epi16(samples, 15);
                const auto lo = _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(samples, sign)), scale);
                const auto hi = _mm_mul_ps(_mm_cvtepi32_ps(_mm_unpackhi_epi16(samples, sign)), scale);
                std::memcpy(output + converted * 8, &lo, sizeof(lo));
                std::memcpy(output + converted * 8 + sizeof(lo), &hi, sizeof(hi));
            }
        } else if (active_channels == 2 && format == MICRORF_FORMAT_INT16) {
            // Treat a complex SC16 sample as one opaque 32-bit lane. Split
            // four time instants without narrowing, including unaligned fragments.
            auto* out0 = static_cast<uint8_t*>(buffs[0]) + produced * 4;
            auto* out1 = static_cast<uint8_t*>(buffs[1]) + produced * 4;
            for (; converted + 4 <= take; converted += 4) {
                const auto* input = payload + (_offset + converted) * 8;
                __m128 a, b;
                std::memcpy(&a, input, sizeof(a));
                std::memcpy(&b, input + 16, sizeof(b));
                const auto left = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2,0,2,0));
                const auto right = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3,1,3,1));
                std::memcpy(out0 + converted * 4, &left, sizeof(left));
                std::memcpy(out1 + converted * 4, &right, sizeof(right));
            }
        } else if (active_channels == 2 && format == MICRORF_FORMAT_FLOAT32) {
            const auto scale = _mm_set1_ps(1.0f / rx_full_scale);
            auto* output0 = static_cast<uint8_t*>(buffs[0]) + produced * 8;
            auto* output1 = static_cast<uint8_t*>(buffs[1]) + produced * 8;
            for (; converted + 1 < take; converted += 2) {
                // Two time instants with I0/Q0/I1/Q1 packed as little-endian s16.
                const auto* input = payload + (_offset + converted) * 8;
                __m128i samples;
                std::memcpy(&samples, input, sizeof(samples));
                const auto sign = _mm_srai_epi16(samples, 15);
                const auto time0 = _mm_cvtepi32_ps(_mm_unpacklo_epi16(samples, sign));
                const auto time1 = _mm_cvtepi32_ps(_mm_unpackhi_epi16(samples, sign));
                const auto lane0 = _mm_mul_ps(_mm_movelh_ps(time0, time1), scale);
                const auto lane1 = _mm_mul_ps(_mm_movehl_ps(time1, time0), scale);
                std::memcpy(output0 + converted * 8, &lane0, sizeof(lane0));
                std::memcpy(output1 + converted * 8, &lane1, sizeof(lane1));
            }
        }
#endif
        for (unsigned c = 0; c < active_channels; ++c) {
            auto* output = static_cast<uint8_t*>(buffs[c]);
            for (size_t n = converted; n < take; ++n) {
                int16_t i, q;
                u230::decode_sc16(payload + 4 * ((_offset + n) * active_channels + c), false, i, q);
                const auto out = produced + n;
                if (format == MICRORF_FORMAT_INT16) {
                    const int16_t values[]{i, q};
                    std::memcpy(output + out * sizeof(values), values, sizeof(values));
                } else {
                    const float values[]{float(i) / rx_full_scale, float(q) / rx_full_scale};
                    std::memcpy(output + out * sizeof(values), values, sizeof(values));
                }
            }
        }
        produced += take;
        _offset += take;
        if (_offset == mtu) {
            _head = (_head + 1) % _queue.size();
            --_size;
            _offset = 0;
        }
    }
    if (reaped_us) _delivery.observe(u230::monotonic_us()-reaped_us);
    if (_metrics && produced) {
        if (!_delivered) _first_delivered = tick;
        // A gap notification and the first post-gap timestamp describe the
        // same boundary. Subsequent fragments follow the new timeline.
        else if (!_gap_reported && tick != _next_tick) ++_delivery_gaps;
        _gap_reported = false;
        _next_tick = tick + produced;
        _delivered += produced;
    }
    return produced;
}

size_t u230_rx_streamer::recv_with_metadata(void* const* buffs, size_t count, int& flags,
                                           api::U230RxMetadata& metadata, long timeout, bool one_packet)
{
    metadata = {};
    uint64_t tick = 0;
    return read(buffs, count, flags, tick, timeout, nullptr, nullptr, &metadata, one_packet);
}

size_t u230_rx_streamer::recv_from_fifo_ticks(void* const* buffs, size_t count, int& flags,
                                            uint64_t& tick, long timeout)
{
    return read(buffs, count, flags, tick, timeout, nullptr);
}

size_t u230_rx_streamer::recv_from_fifo(void* const* buffs, size_t count, int& flags,
                                      long long& time_ns, long timeout)
{
    uint64_t tick = 0;
    uint32_t rate = 0;
    const auto received = read(buffs, count, flags, tick, timeout, &rate);
    if (received) {
        constexpr uint64_t billion = 1000000000;
        constexpr auto maximum = uint64_t(std::numeric_limits<long long>::max());
        const auto seconds = tick / rate;
        const auto ns = (tick % rate) * billion / rate;
        if (seconds > (maximum - ns) / billion)
            throw std::overflow_error("U230 RX tick exceeds nanosecond timestamp range");
        time_ns = static_cast<long long>(seconds * billion + ns);
    }
    return received;
}

void u230_rx_streamer::set_rx_mode(uint8_t mode)
{
    if (mode != api::RX_STREAM_MODE) throw std::invalid_argument("U230 RX supports streaming mode only");
}

void u230_rx_streamer::set_max_sample_nums_per_packet(uint32_t count)
{
    if (count != get_request_num_samps()) throw std::invalid_argument("U230 RX IQ packet size is fixed");
}

size_t u230_rx_streamer::set_recv_param(uint8_t, size_t, uint64_t&, uint8_t, uint8_t)
{
    throw std::logic_error("use U230 RX stream start/stop and FIFO methods");
}

size_t u230_rx_streamer::recv(const buffs_type& buffs, size_t count, uint64_t& tick, uint32_t format)
{
    // Validate pointer count atomically against channel reconfiguration.
    std::array<void*,2> pointers{};
    if (buffs.size() > pointers.size()) throw std::invalid_argument("invalid U230 RX buffer count");
    for (size_t c = 0; c < buffs.size(); ++c) pointers[c] = buffs[c];
    int flags = 0;
    auto received = read(pointers.data(), count, flags, tick, 100000, nullptr, &format);
    if (flags) throw std::runtime_error("U230 RX application FIFO overflow");
    return received;
}

size_t u230_rx_streamer::recv_fifo(const buffs_type& buffs, size_t count)
{
    std::array<void*,2> pointers{};
    if (buffs.size() > pointers.size()) throw std::invalid_argument("invalid U230 RX buffer count");
    for (size_t c = 0; c < buffs.size(); ++c) pointers[c] = buffs[c];
    int flags = 0;
    uint64_t tick = 0;
    auto received = read(pointers.data(), count, flags, tick, 100000, nullptr);
    if (flags) throw std::runtime_error("U230 RX application FIFO overflow");
    return received;
}

void u230_rx_streamer::rx_thread_func(uint32_t)
{
    throw std::logic_error("U230 RX owns its own DMA worker");
}

void u230_rx_streamer::enable_xfft(size_t) { throw std::logic_error("U230 RX FFT is unavailable"); }

void u230_rx_streamer::set_sampleRate(size_t rate)
{
    if (rate != _get_rate()) throw std::invalid_argument("set the U230 sample rate on the Device");
}

}} // namespace sdr::driver
