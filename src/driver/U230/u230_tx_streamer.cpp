#include "u230_tx_streamer.hpp"
#include "u230_iq_protocol.hpp"
#include "sdr/api/Device.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <utility>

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
}

u230_tx_streamer::u230_tx_streamer(Run run, std::function<uint32_t()> rate,
                                   bool mask2, size_t capacity, size_t prefill,
                                   std::shared_ptr<std::recursive_mutex> lifecycle)
    : _run(std::move(run)), _get_rate(std::move(rate)), _mask2(mask2),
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
    if (mask < 1 || mask > 3 || (mask == 2 && !_mask2))
        throw std::invalid_argument("unsupported U230 TX channel mask");
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    std::lock_guard<std::mutex> lock(_mutex);
    if (_worker.joinable()) throw std::logic_error("stop U230 TX before changing channels");
    _mask = mask;
}

api::U230TxStreamReport u230_tx_streamer::playback_report() const
{
    std::lock_guard<std::mutex> lock(_mutex);
    if (!_report) throw std::logic_error("U230 TX has no verified playback report");
    return *_report;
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
    if (meta.has_time || meta.start_of_burst || meta.end_of_burst)
        throw std::invalid_argument("U230 native TX supports untimed continuous IQ only");
    return send(buffers, count, tick, format);
}

size_t u230_tx_streamer::send_for(const buffs_type& buffers, size_t count, uint32_t format,
                                 std::chrono::microseconds timeout)
{
    if (timeout.count() < 0) throw std::invalid_argument("negative U230 TX timeout");
    return enqueue(buffers, count, format, timeout);
}

size_t u230_tx_streamer::enqueue(const buffs_type& buffers, size_t count, uint32_t format,
                                std::optional<std::chrono::microseconds> timeout)
{
    if (format != MICRORF_FORMAT_INT16 && format != MICRORF_FORMAT_FLOAT32)
        throw std::invalid_argument("U230 TX supports CS16 and CF32");
    if (!count) return 0;
    std::unique_lock<std::mutex> lock(_mutex);
    const auto channel_count = channels();
    const auto mtu = 1020 / channel_count;
    if (count % mtu || buffers.size() != channel_count)
        throw std::invalid_argument("U230 TX requires a buffer per channel and whole IQ packets");
    for (size_t channel = 0; channel < channel_count; ++channel)
        if (!buffers[channel]) throw std::invalid_argument("null U230 TX channel buffer");
    const auto generation = _generation;
    const auto ready = [&] {
        return _closed || _generation != generation || _size < _queue.size();
    };
    if (!timeout) _changed.wait(lock, ready);
    else if (timeout->count() && !_changed.wait_for(lock, *timeout, ready)) return 0;
    if (_generation != generation) return 0;
    if (_error) std::rethrow_exception(_error);
    if (_closed) return 0;
    const auto packets = std::min({count / mtu, _queue.size() - _size, max_packets_per_write});
    for (size_t packet = 0; packet < packets; ++packet) {
        auto& payload = _queue[(_head + _size + packet) % _queue.size()];
        for (size_t sample = 0; sample < mtu; ++sample) {
            const auto index = 2 * (packet * mtu + sample);
            for (size_t channel = 0; channel < channel_count; ++channel) {
                int16_t i, q;
                if (format == MICRORF_FORMAT_INT16) {
                    i = load_sample<int16_t>(buffers[channel], index);
                    q = load_sample<int16_t>(buffers[channel], index + 1);
                } else {
                    i = u230::cf32_to_sc16(load_sample<float>(buffers[channel], index));
                    q = u230::cf32_to_sc16(load_sample<float>(buffers[channel], index + 1));
                }
                u230::encode_sc16(payload.data() + 4 * (sample * channel_count + channel), true, i, q);
            }
        }
    }
    // Publish together. A failed conversion cannot leave partially accepted data.
    _size += packets;
    _accepted += packets;
    lock.unlock();
    if (packets) _changed.notify_all();
    return packets * mtu;
}

bool u230_tx_streamer::running() const
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    return _worker.joinable();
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
    if (_worker.joinable()) throw std::logic_error("U230 TX already started");
    api::U230TxStreamOptions options;
    options.channel_mask = _mask;
    options.sample_rate_hz = _get_rate();
    if (!options.sample_rate_hz) throw std::logic_error("initialize AD9361 before starting U230 TX");
    options.packet_count = 0;
    // Keep more H2C batches in flight to absorb host scheduling gaps.
    options.queue_depth = 16;
    options.lead_ticks = options.sample_rate_hz / 50; // 20 ms after application prefill.
    if (reconfigure && _report)
        _settled_samples += _report->samples_per_channel;
    else
        _settled_samples = 0;
    _head = _size = _accepted = 0;
    _report.reset();
    _error = nullptr;
    _worker = std::thread([this, options] { run(options); });
    ++_generation;
    _closed = false;
}

bool u230_tx_streamer::pull(uint8_t* payload, size_t bytes)
{
    std::unique_lock<std::mutex> lock(_mutex);
    if (!_changed.wait_for(lock, source_timeout, [this] { return _size || _closed; }))
        throw std::runtime_error("U230 TX application stopped supplying IQ packets");
    if (!_size) return false;
    const auto& packet = _queue[_head];
    if (bytes != packet.size()) throw std::logic_error("U230 TX backend requested an invalid payload size");
    std::memcpy(payload, packet.data(), bytes);
    _head = (_head + 1) % _queue.size();
    --_size;
    lock.unlock();
    _changed.notify_all();
    return true;
}

void u230_tx_streamer::run(const api::U230TxStreamOptions& options)
{
    try {
        std::unique_lock<std::mutex> lock(_mutex);
        _changed.wait(lock, [this] { return _size >= _prefill || _closed; });
        api::U230TxStreamReport report;
        if (_size) {
            lock.unlock();
            report = _run(options, [this](uint8_t* data, size_t bytes, uint64_t) {
                return pull(data, bytes);
            });
            lock.lock();
        }
        if (!_closed || _size || report.packets != _accepted ||
            report.samples_per_channel != _accepted * (1020 / channels()))
            throw std::runtime_error("U230 TX backend did not drain all accepted packets");
        _report = report;
    } catch (...) {
        std::lock_guard<std::mutex> lock(_mutex);
        _error = std::current_exception();
        _closed = true;
    }
    _changed.notify_all();
}

void u230_tx_streamer::set_stream_tx_stop()
{
    std::lock_guard<std::recursive_mutex> lifecycle(*_lifecycle);
    if (!_worker.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _closed = true;
    }
    _changed.notify_all();
    _worker.join();
    std::lock_guard<std::mutex> lock(_mutex);
    if (_error) std::rethrow_exception(_error);
}

}} // namespace sdr::driver
