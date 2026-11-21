#include "u230_rx_streamer.hpp"
#include "u230_iq_protocol.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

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
                                 bool mask2, size_t capacity)
    : _run(std::move(run)), _get_rate(std::move(rate)), _mask2(mask2), _queue(capacity)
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
    if (mask < 1 || mask > 3 || (mask == 2 && !_mask2))
        throw std::invalid_argument("unsupported U230 RX channel mask");
    std::lock_guard<std::mutex> lock(_mutex);
    require_idle();
    _mask = mask;
}

void u230_rx_streamer::set_sample_format(uint32_t format)
{
    validate_format(format);
    std::lock_guard<std::mutex> lock(_mutex);
    require_idle();
    _format = format;
}

void u230_rx_streamer::_start()
{
    std::lock_guard<std::mutex> lifecycle(_lifecycle);
    std::unique_lock<std::mutex> lock(_mutex);
    require_idle();
    const auto rate = _get_rate();
    if (!rate) throw std::logic_error("initialize AD9361 before starting U230 RX");
    api::U230RxStreamOptions options;
    options.packet_count = 0;
    options.channel_mask = _mask;
    options.sample_rate_hz = rate;
    _head = _size = _offset = 0;
    _gap = _armed = false;
    _stop_requested = false;
    _error = nullptr;
    _rate = rate;
    ++_generation;
    _worker = std::thread([this, options] {
        try {
            _run(options, [this] { return _stop_requested.load(); },
                 [this](const uint8_t* data, size_t bytes) { enqueue(data, bytes); },
                 [this] {
                     std::lock_guard<std::mutex> lock(_mutex);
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
    std::lock_guard<std::mutex> lifecycle(_lifecycle);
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
    auto error = std::exchange(_error, nullptr);
    if (error) std::rethrow_exception(error);
}

void u230_rx_streamer::enqueue(const uint8_t* data, size_t bytes)
{
    if (bytes % packet_size) throw std::runtime_error("U230 RX got a partial IQ packet");
    std::lock_guard<std::mutex> lock(_mutex);
    if (_stop_requested) return;
    const auto count = std::min(bytes / packet_size, _queue.size() - _size);
    for (size_t index = 0; index < count; ++index) {
        auto& packet = _queue[(_head + _size) % _queue.size()];
        std::memcpy(packet.bytes.data(), data + index * packet_size, packet_size);
        packet.gap = std::exchange(_gap, false);
        ++_size;
    }
    _gap = _gap || count != bytes / packet_size;
    if (count) _changed.notify_all();
}

size_t u230_rx_streamer::read(void* const* buffs, size_t count, int& flags, uint64_t& tick,
                            long timeout, uint32_t* rate, const uint32_t* requested_format)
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
        _queue[_head].gap = false;
        flags = api::RX_FIFO_FLAG_DISCONTINUITY_BEFORE;
        return 0;
    }
    const auto& first = _queue[_head].bytes;
    tick = u230::iq_load_le(first.data() + 8, 8) + _offset; // Validated by the DMA pump.
    if (rate) *rate = _rate;
    const size_t mtu = 1020 / active_channels;
    count = std::min(count, size_t(4096)); // Bound mutex hold time against the DMA consumer.
    size_t produced = 0;
    while (_size && produced < count && !_queue[_head].gap) {
        const auto take = std::min(mtu - _offset, count - produced);
        const auto* payload = _queue[_head].bytes.data() + 16;
        for (unsigned c = 0; c < active_channels; ++c) {
            auto* output = static_cast<uint8_t*>(buffs[c]);
            for (size_t n = 0; n < take; ++n) {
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
    return produced;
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
