#include "u230_tx_streamer.hpp"
#include "u230_channel_mode.hpp"
#include "u230_iq_protocol.hpp"
#include "u230_realtime_batch.hpp"
#include "u230_latency.hpp"
#include "u230_worker.hpp"
#include "sdr/api/Device.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <utility>

#ifdef __SSE2__
#include <emmintrin.h>
#endif

namespace sdr { namespace driver {
namespace {
constexpr auto source_timeout = std::chrono::milliseconds(250);
constexpr size_t max_packets_per_write = 32;

template<class T> T load_sample(const void* base, size_t index)
{
    T value;
    std::memcpy(&value, static_cast<const uint8_t*>(base) + index * sizeof(T), sizeof(T));
    return value;
}

// Reject the entire accepted prefix before changing any packet or stream state.
// Applications can retry at the same timestamp after a bad float.
void validate_cf32(const void* input, size_t samples)
{
    size_t n = 0;
#ifdef __SSE2__
    const auto exponent = _mm_set1_epi32(0x7f800000);
    auto invalid = _mm_setzero_si128();
    for (; n + 2 <= samples; n += 2) {
        __m128i bits;
        std::memcpy(&bits, static_cast<const uint8_t*>(input) + 8*n, sizeof(bits));
        invalid = _mm_or_si128(invalid, _mm_cmpeq_epi32(_mm_and_si128(bits, exponent), exponent));
    }
    if (_mm_movemask_epi8(invalid))
        throw u230::iq_protocol_error(u230::iq_error_code::nonfinite_sample);
#endif
    for (; n < samples; ++n)
        if (!std::isfinite(load_sample<float>(input, 2*n)) ||
            !std::isfinite(load_sample<float>(input, 2*n+1)))
            throw u230::iq_protocol_error(u230::iq_error_code::nonfinite_sample);
}

#ifdef __SSE2__
// Each 32-bit lane holds I,Q on the host and Q,I on the TX wire.
// Preserve all 16 bits; both pointers may be unaligned after a short write.
__m128i pack_four_sc16(const uint8_t* input)
{
    __m128i iq;
    std::memcpy(&iq, input, sizeof(iq));
    return _mm_or_si128(_mm_slli_epi32(iq, 16), _mm_srli_epi32(iq, 16));
}

// A fragment never crosses a packet boundary. Keep the last 0..3 frames
// scalar: the dual-channel MTU is 510, and either input may be unaligned.
void pack_dual_sc16(uint8_t* dst, const uint8_t* a, const uint8_t* b, size_t count) noexcept
{
    size_t n = 0;
    for (; n + 4 <= count; n += 4) {
        const auto x = pack_four_sc16(a + 4*n);
        const auto y = pack_four_sc16(b + 4*n);
        const auto first = _mm_unpacklo_epi32(x, y);
        const auto last = _mm_unpackhi_epi32(x, y);
        std::memcpy(dst + 8*n, &first, sizeof(first));
        std::memcpy(dst + 8*n + 16, &last, sizeof(last));
    }
    for (; n < count; ++n) {
        u230::encode_sc16(dst + 8*n, true, load_sample<int16_t>(a, 2*n), load_sample<int16_t>(a, 2*n+1));
        u230::encode_sc16(dst + 8*n + 4, true, load_sample<int16_t>(b, 2*n), load_sample<int16_t>(b, 2*n+1));
    }
}

// Four complex samples, with the same truncation and Q/I wire order as encode_sc16.
void pack_four_cf32(uint8_t* out, const uint8_t* input)
{
    const auto convert = [](const uint8_t* src) {
        __m128 x;
        std::memcpy(&x, src, sizeof(x));
        x = _mm_min_ps(_mm_set1_ps(1.f), _mm_max_ps(_mm_set1_ps(-1.f), x));
        x = _mm_shuffle_ps(x, x, _MM_SHUFFLE(2,3,0,1));
        return _mm_cvttps_epi32(_mm_mul_ps(x, _mm_set1_ps(32767.f)));
    };
    const auto packed = _mm_packs_epi32(convert(input), convert(input+16));
    std::memcpy(out, &packed, sizeof(packed));
}
#endif
}

u230_tx_streamer::u230_tx_streamer(Run run, std::function<uint32_t()> rate,
                                   bool mask2, size_t capacity, size_t prefill,
                                   std::shared_ptr<std::recursive_mutex> lifecycle, bool r1)
    : _run(std::move(run)), _get_rate(std::move(rate)), _mask2(mask2), _r1(r1),
      _prefill(prefill), _queue(capacity),
      _lifecycle(lifecycle ? std::move(lifecycle) : std::make_shared<std::recursive_mutex>())
{
    if (!_run || !_get_rate || !prefill || prefill > capacity)
        throw std::invalid_argument("invalid U230 TX backend");
}

u230_tx_streamer::~u230_tx_streamer()
{
    try { set_stream_tx_stop(); } catch (...) {} // Explicit STOP reports cleanup faults.
}

void u230_tx_streamer::set_channel_mask(uint8_t mask)
{
    if (mask < 1 || mask > 3 || (_r1 && mask != 1) || (mask == 2 && !_mask2))
        throw std::invalid_argument("unsupported U230 TX channel mask");
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    std::lock_guard<std::mutex> lock(_mutex);
    if (_worker.joinable() && !_standby) throw std::logic_error("stop U230 TX before changing channels");
    _mask = mask;
}

api::U230TxStreamReport u230_tx_streamer::playback_report() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_report) throw std::logic_error("U230 TX has no verified playback report");
    return *_report;
}

void u230_tx_streamer::enable_realtime_tx()
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    std::lock_guard<std::mutex> lock(_mutex);
    if (_standby) return;
    if (_worker.joinable()) throw std::logic_error("stop U230 TX before changing DMA mode");
    // With MCL_FUTURE creating the worker faults in its entire stack. Do
    // this before RX starts. Standby owns no DMA or hardware resources.
    if (u230::latency_enabled()) _packet_times.resize(_queue.size());
    _worker = std::thread([this] {
        u230::configure_worker("iqtaxi-u230-tx",{});
        std::unique_lock<std::mutex> lock(_mutex);
        _data.wait(lock, [this] { return !_standby; });
        if (!_worker_options) return;
        const auto options = *_worker_options;
        _worker_options.reset();
        lock.unlock();
        run(options);
    });
    _standby = true;
    _realtime = true;
}

uint32_t u230_tx_streamer::timed_sample_rate_hz() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (_error) std::rethrow_exception(_error);
    return _closed ? 0 : _timed_rate;
}

void u230_tx_streamer::set_start_tick(uint64_t tick)
{
    // The pump reserves zero for relative, untimed startup.
    if (!tick) throw std::invalid_argument("U230 absolute TX tick must be nonzero");
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    std::lock_guard<std::mutex> lock(_mutex);
    if ((_worker.joinable() && !_standby) || !_closed)
        throw std::logic_error("set U230 TX start tick before starting the stream");
    u230::validate_tx_grid(_mask, _get_rate(), tick, _r1);
    _pending_first_tick = tick;
}

size_t u230_tx_streamer::get_num_channels() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    return channels();
}

size_t u230_tx_streamer::get_max_num_samps() const { return 1020 / get_num_channels(); }

void u230_tx_streamer::set_tx_source(uint32_t source)
{
    if (source != 1) throw std::invalid_argument("U230 TX streamer supports IQ only");
}

void u230_tx_streamer::dds_ctrl(uint32_t)
{
    throw std::logic_error("U230 TX streamer does not control DDS");
}

size_t u230_tx_streamer::send(const buffs_type& buffers, size_t count, uint64_t&, uint32_t format)
{
    return enqueue(buffers, count, format, std::nullopt);
}

size_t u230_tx_streamer::send_nonblocking(const buffs_type& buffers, size_t count, uint64_t&, uint32_t format)
{
    return enqueue(buffers, count, format, std::chrono::microseconds(0));
}

size_t u230_tx_streamer::send_with_metadata(const buffs_type& buffers, size_t count, uint64_t& tick,
                                            uint32_t format, const api::tx_packet_metadata& meta)
{
    (void)tick;
    return enqueue(buffers, count, format, std::nullopt, &meta);
}

size_t u230_tx_streamer::send_for(const buffs_type& buffers, size_t count, uint32_t format,
                                 std::chrono::microseconds timeout)
{
    if (timeout.count() < 0) throw std::invalid_argument("negative U230 TX timeout");
    return enqueue(buffers, count, format, timeout);
}

size_t u230_tx_streamer::send_for_with_metadata(const buffs_type& buffers, size_t count,
        uint32_t format, const api::tx_packet_metadata& metadata,
        std::chrono::microseconds timeout)
{
    if (timeout.count() < 0) throw std::invalid_argument("negative U230 TX timeout");
    return enqueue(buffers, count, format, timeout, &metadata);
}

size_t u230_tx_streamer::enqueue(const buffs_type& buffers, size_t count, uint32_t format,
                                std::optional<std::chrono::microseconds> timeout,
                                const api::tx_packet_metadata* metadata)
{
    if (format != MICRORF_FORMAT_INT16 && format != MICRORF_FORMAT_FLOAT32)
        throw std::invalid_argument("U230 TX supports CS16 and CF32");
    std::unique_lock<std::mutex> lock(_mutex);
    if (!count) {
        if (metadata && metadata->flags_valid && metadata->end_of_burst) {
            const auto generation = _generation;
            _space.wait(lock, [this] { return !_packing; });
            if (_generation != generation) return 0;
            if (_closed) throw std::logic_error("U230 TX EOB without an active stream");
            const auto previous_size = _size;
            if (_partial_samples) flush_partial_locked(channels(), 1020 / channels());
            _closed = true;
            publish_locked(previous_size);
            lock.unlock();
            _data.notify_one();
            _space.notify_all();
        }
        return 0;
    }
    const auto channel_count = channels();
    const auto mtu = 1020 / channel_count;
    if (buffers.size() != channel_count)
        throw std::invalid_argument("U230 TX requires a buffer per channel");
    for (size_t channel = 0; channel < channel_count; ++channel)
        if (!buffers[channel]) throw std::invalid_argument("null U230 TX channel buffer");
    const auto generation = _generation;
    const auto available_samples = [&]() -> size_t {
        const auto free_packets = _queue.size() - _size;
        const auto capacity = free_packets * mtu;
        return capacity > _partial_samples ? capacity - _partial_samples : 0;
    };
    const auto ready = [&] {
        return _closed || _generation != generation || (!_packing && available_samples() != 0);
    };
    if (!timeout) _space.wait(lock, ready);
    else if (timeout->count() && !_space.wait_for(lock, *timeout, ready)) return 0;
    if (_generation != generation) return 0;
    if (_error) std::rethrow_exception(_error);
    if (_closed || _packing) return 0;
    if (metadata && metadata->flags_valid) {
        if (metadata->start_of_burst && _accepted_samples)
            throw std::invalid_argument("U230 TX start-of-burst received after samples were accepted");
        if (metadata->has_time) {
            if (_elastic && _accepted_samples)
                throw std::invalid_argument("U230 elastic TX supports only a timed first sample");
            if (!_expected_tick || metadata->timestamp != *_expected_tick)
                throw std::invalid_argument("U230 TX timestamp is not contiguous with the active burst");
        }
    }
    const auto max_input = std::min(available_samples(), max_packets_per_write * mtu);
    const auto accepted = std::min(count, max_input);
    if (!accepted) return 0;
    if (_expected_tick && accepted > UINT64_MAX - *_expected_tick)
        throw std::overflow_error("U230 TX timestamp crosses the 64-bit tick limit");
    const bool reached_eob = metadata && metadata->flags_valid && metadata->end_of_burst && accepted == count;
    if (format == MICRORF_FORMAT_FLOAT32) {
        for (size_t channel = 0; channel < channel_count; ++channel)
            validate_cf32(buffers[channel], accepted);
    }
    auto previous_size = _size;
    size_t sample = 0;
#ifdef __SSE2__
    if (channel_count == 2 && format == MICRORF_FORMAT_INT16) {
        // Admission reserved enough free slots. Consumers can only advance
        // the head and reduce _size equally, so the unpublished tail is
        // stable even across wrap. No writer, STOP or EOB can overtake it.
        auto slot = (_head + _size) % _queue.size();
        auto partial = _partial_samples;
        const auto* a = static_cast<const uint8_t*>(buffers[0]);
        const auto* b = static_cast<const uint8_t*>(buffers[1]);
        const bool release = _policy != u230::TxPolicy::legacy && accepted >= mtu;
        if (release) {
            _packing = true;
            lock.unlock();
        }
        size_t packets = 0;
        while (sample < accepted) {
            const auto span = std::min(accepted - sample, mtu - partial);
            const bool full = partial + span == mtu;
            auto* dst = full ? _queue[slot].data() : _partial_payload.data();
            if (full && partial) std::memcpy(dst, _partial_payload.data(), 8*partial);
            pack_dual_sc16(dst + 8*partial, a + 4*sample, b + 4*sample, span);
            sample += span;
            partial += span;
            if (full) {
                if (_measure) _packet_times[slot].ready = u230::monotonic_us();
                if (++slot == _queue.size()) slot = 0;
                ++packets;
                partial = 0;
            }
        }
        if (release) {
            lock.lock();
            _packing = false;
            _space.notify_all();
            if (_error) std::rethrow_exception(_error);
            previous_size = _size;
        }
        _partial_samples = partial;
        _size += packets;
        _accepted += packets;
    }
#endif
    while (sample < accepted) {
#ifdef __SSE2__
        if (channel_count == 1) {
            const size_t span = std::min(accepted - sample, mtu - _partial_samples);
            if (span >= 4) {
                const auto* src = static_cast<const uint8_t*>(buffers[0]);
                auto* dst = _partial_payload.data() + 4*_partial_samples;
                const size_t bulk = span - span % 4;
                if (format == MICRORF_FORMAT_INT16) {
                    for (size_t n = 0; n < bulk; n += 4) {
                        const auto qi = pack_four_sc16(src + 4*(sample+n));
                        std::memcpy(dst + 4*n, &qi, sizeof(qi));
                    }
                } else {
                    for (size_t n = 0; n < bulk; n += 4)
                        pack_four_cf32(dst + 4*n, src + 8*(sample+n));
                }
                sample += bulk;
                _partial_samples += bulk;
                if (_partial_samples == mtu) flush_partial_locked(channel_count, mtu);
                continue;
            }
        }
#endif
        for (size_t channel = 0; channel < channel_count; ++channel) {
            int16_t i, q;
            const auto index = 2 * sample;
            if (format == MICRORF_FORMAT_INT16) {
                i = load_sample<int16_t>(buffers[channel], index);
                q = load_sample<int16_t>(buffers[channel], index + 1);
            } else {
                i = u230::cf32_to_sc16(load_sample<float>(buffers[channel], index));
                q = u230::cf32_to_sc16(load_sample<float>(buffers[channel], index + 1));
            }
            auto* target = _partial_payload.data() + 4 * (_partial_samples * channel_count + channel);
            u230::encode_sc16(target, true, i, q);
        }
        ++sample;
        if (++_partial_samples == mtu) flush_partial_locked(channel_count, mtu);
    }
    _accepted_samples += accepted;
    if (_expected_tick) *_expected_tick += accepted;
    if (reached_eob) {
        if (_partial_samples) flush_partial_locked(channel_count, mtu);
        _closed = true;
    }
    // A partial write cannot satisfy either the preload or the packet wait.
    // Only the DMA worker waits for data. EOB also releases blocked writers.
    const bool complete = _size != previous_size;
    publish_locked(previous_size);
    lock.unlock();
    if (complete || reached_eob) _data.notify_one();
    if (reached_eob) _space.notify_all();
    return accepted;
}

// Stamp only this write's complete packets, immediately before releasing
// the producer lock. Older packets can still be queued across multiple writes.
void u230_tx_streamer::publish_locked(size_t previous_size)
{
    if (!_measure || _size == previous_size) return;
    const auto now = u230::monotonic_us();
    for (auto i = previous_size; i < _size; ++i)
        _packet_times[(_head + i) % _queue.size()].published = now;
}

void u230_tx_streamer::flush_partial_locked(unsigned channel_count, unsigned samples_per_packet)
{
    if (!_partial_samples) return;
    if (_size == _queue.size())
        throw std::logic_error("U230 TX partial packet has no queue slot");
    const auto used = size_t(_partial_samples) * channel_count * 4;
    const auto total = size_t(samples_per_packet) * channel_count * 4;
    std::fill(_partial_payload.begin() + used, _partial_payload.begin() + total, 0);
    const auto slot = (_head + _size) % _queue.size();
    _queue[slot] = _partial_payload;
    if (_measure) _packet_times[slot].ready = u230::monotonic_us();
    ++_size;
    ++_accepted;
    _partial_payload.fill(0);
    _partial_samples = 0;
}

bool u230_tx_streamer::running() const
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    return _worker.joinable() && !_standby;
}

void u230_tx_streamer::set_stream_tx_start() { start(false); }

void u230_tx_streamer::start_after_reconfigure() { start(true); }

uint64_t u230_tx_streamer::total_played_samples() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_report) throw std::logic_error("U230 TX playback report requires successful STOP");
    return _settled_samples + _report->samples_per_channel;
}

void u230_tx_streamer::start(bool reconfigure)
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    std::lock_guard<std::mutex> lock(_mutex);
    if (_worker.joinable() && !_standby) throw std::logic_error("U230 TX already started");
    _measure = u230::latency_enabled();
    if (_measure) _packet_times.resize(_queue.size());
    api::U230TxStreamOptions options;
    options.channel_mask = _mask;
    options.sample_rate_hz = _get_rate();
    if (!options.sample_rate_hz) throw std::logic_error("initialize AD9361 before starting U230 TX");
    options.packet_count = 0;
    // The ordered pump gathers one packets_per_dma batch from the live source
    // before each DMA submit. Keep that batch below the application prefill so
    // the FPGA cannot drain its initial queue while the next batch is formed.
    options.packets_per_dma = 16;
    // Keep more H2C batches in flight to absorb host scheduling gaps.
    options.queue_depth = 16;
    options.lead_ticks = options.sample_rate_hz / 50; // 20 ms after application prefill.
    options.first_tick = _pending_first_tick.value_or(0);
    u230::validate_tx_grid(_mask, options.sample_rate_hz, options.first_tick, _r1);
    const auto* continuity = std::getenv("IQTAXI_U230_TX_CONTINUITY");
    if (continuity && std::strcmp(continuity,"strict") && std::strcmp(continuity,"elastic"))
        throw std::invalid_argument("IQTAXI_U230_TX_CONTINUITY must be strict or elastic");
    _elastic = continuity && !std::strcmp(continuity,"elastic");
    // validate_tx_grid enforces R1 lane constraints. The active TX bank
    // advertises elastic playback independently of the physical format.
    _idle_us = 0;
    _policy = _realtime && _pending_first_tick ? u230::realtime_tx_policy() : u230::TxPolicy::legacy;
    const auto cpu = _realtime && _pending_first_tick ? u230::realtime_cpu("IQTAXI_U230_RT_TX_CPU") : u230::WorkerCpus{};
    if (_realtime && _pending_first_tick) {
        // Round down so the first 1 ms write suffices without waiting for
        // the next subframe. Bound the batch to the 32-packet startup limit.
        const unsigned divisor = 1000 * (1020 / channels());
        const auto normal = std::clamp(options.sample_rate_hz / divisor, 1u, 32u);
        constexpr auto key = "IQTAXI_U230_RT_TX_MAX_PACKETS";
        const auto* cap = std::getenv(key);
        const bool automatic = cap && !std::strcmp(cap, "auto");
        // Widen only the measured 30.72 MS/s single-channel profile.
        _auto_tx4 = automatic && channels()==1 && options.sample_rate_hz==30720000;
        options.packets_per_dma = automatic ? std::min(normal, _auto_tx4 ? 4u : 3u)
                                            : u230::realtime_batch(key,normal);
    }
#ifdef __linux__
    // Pin the waiting thread before waking it, avoiding a migration between
    // the first timed send and DMA setup. A failed pin leaves START retryable.
    if (_standby) u230::set_worker_cpu(_worker.native_handle(),"iqtaxi-u230-tx",cpu);
#endif
    _timed_rate = _pending_first_tick ? options.sample_rate_hz : 0;
    _expected_tick = _pending_first_tick;
    _pending_first_tick.reset();
    if (reconfigure && _report)
        _settled_samples += _report->samples_per_channel;
    else
        _settled_samples = 0;
    _head = _size = _accepted = _accepted_samples = 0;
    _partial_payload.fill(0);
    _partial_samples = 0;
    _report.reset();
    _error = nullptr;
    if (_standby) {
        _worker_options = options;
        _standby = false;
        _data.notify_one();
    } else {
        _worker = std::thread([this, options, cpu] { run(options, cpu); });
    }
    ++_generation;
    _closed = false;
}

bool u230::LiveTxSource::operator()(uint8_t* payload, size_t bytes, uint64_t) const
{
    return stream->pull(payload, bytes, *this);
}

bool u230_tx_streamer::pull(uint8_t* payload, size_t bytes, const u230::LiveTxSource& live)
{
    if (bytes != _partial_payload.size()) throw std::logic_error("U230 TX backend requested an invalid payload size");
    return pull_ready(payload,1,&live.timing,&live.empty_open)!=0;
}

// Wait only for the first complete packet. Copy the available prefix straight
// into the owned DMA slot, leaving each 16-byte header for the pump.
unsigned u230_tx_streamer::pull_ready(uint8_t* payload, unsigned limit,
    u230::TxPullTiming* timing, bool* empty_open)
{
    const auto entered = _measure ? u230::monotonic_us() : 0;
    std::unique_lock<std::mutex> lock(_mutex);
    const auto locked = _measure ? u230::monotonic_us() : 0;
    const bool waited = !_size && !_closed;
    const unsigned partial = _size ? 0 : _partial_samples;
    if (waited) {
        const auto ready = [this] { return _size || _closed; };
        if (_elastic) {
            const auto begin = u230::monotonic_us();
            _data.wait(lock, ready);
            _idle_us += u230::monotonic_us()-begin;
        } else if (!_data.wait_for(lock, source_timeout, ready)) {
            throw std::runtime_error("U230 TX application stopped supplying IQ packets");
        }
    }
    if (!_size) return 0;
    const unsigned count = unsigned(std::min<size_t>(_size,limit));
    const auto taken = _measure ? u230::monotonic_us() : 0;
    for (unsigned i=0;i<count;++i) {
        if (_measure) {
            const auto& stamp = _packet_times[_head];
            timing[i] = {entered,stamp.ready,taken,i ? 0u : partial,locked,stamp.published,waited && !i};
        }
        const auto& packet = _queue[_head];
        std::memcpy(payload+i*4096,packet.data(),packet.size());
        _head = (_head+1)%_queue.size();
    }
    // Writers block only on a full queue. Wake all on the transition to
    // non-full since several small writes may fit in one returned slot.
    const bool was_full = _size == _queue.size();
    _size -= count;
    if (empty_open) *empty_open = !_size && !_closed;
    lock.unlock();
    if (was_full) _space.notify_all();
    return count;
}

void u230_tx_streamer::run(const api::U230TxStreamOptions& options, std::optional<u230::WorkerCpus> setup_cpu)
{
    try {
        if (setup_cpu) u230::configure_worker("iqtaxi-u230-tx",*setup_cpu);
        std::unique_lock<std::mutex> lock(_mutex);
        // A reactive producer cannot prefill several future subframes. Start
        // preparing the ring on the first packet; the pump fills one batch.
        const size_t threshold = _realtime && _timed_rate ? 1 : _prefill;
        _data.wait(lock, [this,threshold] { return _size >= threshold || _closed; });
        api::U230TxStreamReport report;
        if (_size) {
            const char* ready = std::getenv("IQTAXI_U230_RT_TX_READY");
            const bool submit_ready = _realtime && _timed_rate && ready && !std::strcmp(ready,"1");
            lock.unlock();
            u230::LiveTxSource live{this, submit_ready, _policy};
            if (_elastic) live.idle_us = &_idle_us;
            if (_timed_rate && _auto_tx4) live.preload_limit = 3;
            if (_policy != u230::TxPolicy::legacy)
                live.take_ready = [](u230_tx_streamer* stream, uint8_t* dst, unsigned cap, u230::TxPullTiming* times) {
                    return stream->pull_ready(dst,cap,times,nullptr);
                };
            report = _run(options, live);
            lock.lock();
        }
        if (!_closed || _size || report.packets != _accepted ||
            report.samples_per_channel != _accepted * (1020 / channels()))
            throw std::runtime_error("U230 TX backend did not drain all accepted packets");
        _report = report;
        if (_measure && _accepted_samples)
            std::fprintf(stderr,"U230_TIME tx_accepted useful=%llu padding=%llu\n",
                (unsigned long long)_accepted_samples,
                (unsigned long long)(report.samples_per_channel - _accepted_samples));
    } catch (...) {
        std::lock_guard<std::mutex> lock(_mutex);
        _error = std::current_exception();
        _closed = true;
    }
    _space.notify_all();
}

void u230_tx_streamer::set_stream_tx_stop()
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    if (!_worker.joinable()) return;
    {
        std::unique_lock<std::mutex> lock(_mutex);
        _standby = false;
        const auto channel_count = channels();
        const auto mtu = 1020 / channel_count;
        _space.wait(lock, [this] { return !_packing && (_size < _queue.size() || !_partial_samples); });
        const auto previous_size = _size;
        if (_partial_samples) flush_partial_locked(channel_count, mtu);
        _closed = true;
        publish_locked(previous_size);
    }
    _data.notify_one();
    _space.notify_all();
    _worker.join();
    std::lock_guard<std::mutex> lock(_mutex);
    if (_error) std::rethrow_exception(_error);
}

}} // namespace sdr::driver
