#include "u230_pcie_transport.hpp"
#include "u230_windows_control.hpp"
#include "sdr/api/U230ControlDevice.hpp"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <ant_pcie_win.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <optional>
#include <system_error>
#include <thread>
#include <vector>

namespace sdr::driver::u230 {
namespace {
using Clock = std::chrono::steady_clock;

int fail(int code) { errno = code; return -1; }

int mapped_error(DWORD error)
{
    switch (error) {
    case ERROR_ACCESS_DENIED: return EACCES;
    case ERROR_SHARING_VIOLATION:
    case ERROR_BUSY: return EBUSY;
    case ERROR_NO_MORE_ITEMS:
    case ERROR_NO_MORE_FILES: return EAGAIN;
    case ERROR_SEM_TIMEOUT:
    case ERROR_TIMEOUT: return ETIMEDOUT;
    case ERROR_INVALID_FUNCTION:
    case ERROR_NOT_SUPPORTED: return EOPNOTSUPP;
    case ERROR_DEVICE_NOT_CONNECTED:
    case ERROR_FILE_NOT_FOUND: return ENODEV;
    case ERROR_INVALID_PARAMETER: return EINVAL;
    default: return EIO;
    }
}

template<class Fn> int driver_call(Fn operation)
{
    try { operation(); return 0; }
    catch (const std::system_error& e) { return fail(mapped_error(e.code().value())); }
}

constexpr unsigned result_bytes = sizeof(ANT_PCIE_RING_RESULT_V1);
}

struct PcieTransport::State {
    explicit State(unsigned index) : device(index) {}
    windows_control device;
    std::optional<std::array<unsigned, 8>> control_reply;
    std::array<std::vector<uint8_t>, 2> mapped{
        std::vector<uint8_t>(4u * 1024u * 1024u), std::vector<uint8_t>(4u * 1024u * 1024u)};
    struct Ring {
        std::vector<std::vector<uint8_t>> buffers;
        std::deque<std::pair<unsigned, unsigned>> pending;
    };
    std::array<Ring, 2> ring;
};

PcieTransport::PcieTransport(int fpga_id)
{
    if (fpga_id < 0) throw std::invalid_argument("U230 FPGA ID must be nonnegative");
    try { _state = std::make_unique<State>(static_cast<unsigned>(fpga_id)); }
    catch (const std::system_error& e) {
        throw api::U230AccessError(mapped_error(e.code().value()), e.what());
    }
}
PcieTransport::~PcieTransport() = default;

int PcieTransport::block_write(unsigned channel, unsigned* buffer, unsigned words, long long timeout_ms)
{
    if (channel != 0 || words != 8) return fail(EOPNOTSUPP);
    if (timeout_ms <= 0) return fail(EINVAL);
    _state->control_reply.reset();
    const auto timeout = static_cast<ULONG>(std::min<long long>(timeout_ms, ANT_PCIE_CONTROL_MAX_TIMEOUT_MS));
    ANT_PCIE_CONTROL_V1 input{ANT_PCIE_ABI_VERSION, timeout, {}};
    std::memcpy(input.command, buffer, sizeof(input.command));
    std::array<unsigned, 8> result{};
    DWORD count = 0;
    if (!_state->device.ioctl(IOCTL_ANT_PCIE_CONTROL, &input, sizeof(input),
                              result.data(), sizeof(result), count)) return fail(mapped_error(GetLastError()));
    if (count != sizeof(result)) return fail(EIO);
    _state->control_reply = result;
    return words;
}

int PcieTransport::block_read(unsigned channel, unsigned* buffer, unsigned words, long long)
{
    if (channel != 0 || words != 8) return fail(EOPNOTSUPP);
    if (!_state->control_reply) return fail(EIO);
    std::memcpy(buffer, _state->control_reply->data(), ANT_PCIE_CONTROL_BYTES);
    _state->control_reply.reset();
    return words;
}

void* PcieTransport::map_dma(unsigned channel, Direction direction)
{
    if (channel == 1) return _state->mapped[direction == Direction::Tx].data();
    errno = EOPNOTSUPP;
    return nullptr;
}

int PcieTransport::transfer_mapped(unsigned channel, Direction direction, unsigned words, long long timeout_ms)
{
    if (channel != 1 || words != 1024) return fail(EOPNOTSUPP);
    if (timeout_ms <= 0) return fail(EINVAL);
    const auto timeout = static_cast<uint32_t>(std::min<long long>(timeout_ms, ANT_PCIE_CONTROL_MAX_TIMEOUT_MS));
    const bool tx = direction == Direction::Tx;
    const auto rc = driver_call([&] {
        std::array<uint8_t, 4096> packet{};
        if (tx) {
            std::copy_n(_state->mapped[1].data(), packet.size(), packet.data());
            _state->device.send_iq_packet(packet, timeout);
        } else {
            packet = _state->device.receive_iq_packet(timeout);
            std::copy(packet.begin(), packet.end(), _state->mapped[0].data());
        }
    });
    return rc == 0 ? static_cast<int>(words) : rc;
}

uint32_t PcieTransport::max_ring_slots() noexcept { return ANT_PCIE_RING_SLOTS; }

int PcieTransport::ring_setup(Direction direction, unsigned channel, unsigned slots, unsigned slot_bytes)
{
    if (channel != 1 || !slots || slots > max_ring_slots() ||
        !slot_bytes || slot_bytes > ANT_PCIE_RING_SLOT_BYTES) return fail(EINVAL);
    const bool tx = direction == Direction::Tx;
    auto& ring = _state->ring[tx];
    if (!ring.buffers.empty()) return fail(EBUSY);
    std::vector<std::vector<uint8_t>> buffers(slots, std::vector<uint8_t>(slot_bytes + result_bytes));
    if (driver_call([&] { _state->device.open_ring(tx); })) return -1;
    ring.buffers = std::move(buffers);
    return 0;
}

uint8_t* PcieTransport::ring_buffer(Direction direction, unsigned slot)
{
    auto& buffers = _state->ring[direction == Direction::Tx].buffers;
    if (slot < buffers.size()) return buffers[slot].data() + result_bytes;
    errno = EINVAL;
    return nullptr;
}

int PcieTransport::ring_submit(Direction direction, unsigned slot, unsigned words, WindowsIoctlTiming* timing)
{
    const bool tx = direction == Direction::Tx;
    auto& ring = _state->ring[tx];
    if (slot >= ring.buffers.size() || !words ||
        words > (ring.buffers[slot].size() - result_bytes) / 4) return fail(EINVAL);
    const unsigned bytes = words * 4;
    ring.pending.emplace_back(slot, bytes);
    if (driver_call([&] { _state->device.submit_ring(tx, slot, bytes, ring.buffers[slot].data() + result_bytes, timing); })) {
        ring.pending.pop_back();
        return -1;
    }
    return 0;
}

int PcieTransport::ring_reap(Direction direction, Completion& completion, unsigned timeout_ms)
{
    const bool tx = direction == Direction::Tx;
    auto& ring = _state->ring[tx];
    if (ring.pending.empty()) return fail(EAGAIN);
    const auto [slot, requested] = ring.pending.front();
    ANT_PCIE_RING_V1 input{ANT_PCIE_ABI_VERSION, ANT_PCIE_RING_REAP_RESULT, tx, slot, requested};
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    do {
        DWORD returned = 0;
        auto* out = ring.buffers[slot].data();
        if (_state->device.ioctl(IOCTL_ANT_PCIE_IQ_RING, &input, sizeof(input),
                                 out, result_bytes + (tx ? 0 : requested), returned)) {
            ANT_PCIE_RING_RESULT_V1 result{};
            if (returned < result_bytes) return fail(EIO);
            std::memcpy(&result, out, result_bytes);
            if (result.bytes > requested || result.bytes % 4 ||
                returned != result_bytes + (tx || result.error ? 0 : result.bytes)) return fail(EIO);
            completion = {slot, result.bytes / 4, result.error == 4 ? -ECANCELED : result.error ? -EIO : 0};
            ring.pending.pop_front();
            return 0;
        }
        const auto error = mapped_error(GetLastError());
        if (error != EAGAIN) return fail(error);
        std::this_thread::yield();
    } while (Clock::now() < deadline);
    return fail(ETIMEDOUT);
}

int PcieTransport::ring_close(Direction direction)
{
    const bool tx = direction == Direction::Tx;
    if (driver_call([&] { _state->device.close_ring(tx); })) return -1;
    _state->ring[tx] = {};
    return 0;
}

int PcieTransport::settle(unsigned command, bool tx, unsigned generation, unsigned timeout,
                          Settlement& result)
{
    ANT_PCIE_RING_SETTLE_V1 input{ANT_PCIE_ABI_VERSION, command, tx, generation, timeout, 0, 0};
    DWORD size = 0;
    if (!_state->device.ioctl(IOCTL_ANT_PCIE_RING_SETTLE, &input, sizeof(input), &input, sizeof(input), size))
        return fail(mapped_error(GetLastError()));
    if (size != sizeof(input)) return fail(EIO);
    result = {input.generation, input.status, input.settled != 0};
    return 0;
}

int PcieTransport::rx_recovery_guard(bool acquire)
{
    Settlement result{};
    return settle(acquire ? ANT_PCIE_RX_RECOVERY_ACQUIRE : ANT_PCIE_RX_RECOVERY_RELEASE,
                  false, 0, 0, result);
}
int PcieTransport::rx_stop_query(Settlement& result)
{
    return settle(ANT_PCIE_RING_RX_STOP_QUERY, false, 0, 0, result);
}
int PcieTransport::rx_stop(uint32_t generation, unsigned timeout, Settlement& result)
{
    return settle(ANT_PCIE_RING_RX_STOP, false, generation, timeout, result);
}
int PcieTransport::cancel_query(Direction direction, Settlement& result)
{
    return settle(ANT_PCIE_RING_QUERY, direction == Direction::Tx, 0, 0, result);
}
int PcieTransport::cancel_all(Direction direction, uint32_t generation, unsigned timeout, Settlement& result)
{
    return settle(ANT_PCIE_RING_CANCEL, direction == Direction::Tx, generation, timeout, result);
}
} // namespace sdr::driver::u230
