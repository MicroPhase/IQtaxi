#pragma once

#include <cstdint>
#include <memory>
#ifdef _WIN32
#include <chrono>
#endif

namespace sdr { namespace driver { namespace u230 {

#ifdef _WIN32
struct WindowsIoctlTiming {
    std::chrono::steady_clock::duration submit{}, wait{};
    bool pending = false;
};
#endif

// Private transport boundary. Calls preserve the driver's return value and errno.
// Buffer sizes for setup are in bytes; transfer lengths and actual completions
// are in DWORDs. A failed reap is not a terminal and does not hand back a slot.
class
#if !defined(_WIN32)
    __attribute__((visibility("hidden")))
#endif
    PcieTransport {
public:
    enum class Direction { Rx, Tx };

    struct Completion {
        unsigned slot;
        unsigned length_dw;
        int error;
    };

    struct Settlement {
        uint32_t generation;
        uint32_t status;
        bool settled;
    };

    explicit PcieTransport(int fpga_id);
    ~PcieTransport();
    PcieTransport(const PcieTransport&) = delete;
    PcieTransport& operator=(const PcieTransport&) = delete;

    int block_write(unsigned channel, unsigned* buffer, unsigned words, long long timeout_ms);
    int block_read(unsigned channel, unsigned* buffer, unsigned words, long long timeout_ms);
    void* map_dma(unsigned channel, Direction direction);
    int transfer_mapped(unsigned channel, Direction direction, unsigned words, long long timeout_ms);

    static uint32_t max_ring_slots() noexcept;
    int ring_setup(Direction direction, unsigned channel, unsigned slots, unsigned slot_bytes);
    uint8_t* ring_buffer(Direction direction, unsigned slot);
#ifdef _WIN32
    int ring_submit(Direction direction, unsigned slot, unsigned words, WindowsIoctlTiming* timing = nullptr);
#else
    int ring_submit(Direction direction, unsigned slot, unsigned words);
#endif
    int ring_reap(Direction direction, Completion& completion, unsigned timeout_ms);
    int ring_close(Direction direction);
    int rx_recovery_guard(bool acquire);

#ifdef IQTAXI_HAS_U230_RX_STOP
    int rx_stop_query(Settlement& settlement);
    int rx_stop(uint32_t generation, unsigned timeout_ms, Settlement& settlement);
#endif
#ifdef IQTAXI_HAS_U230_CANCEL
    int cancel_query(Direction direction, Settlement& settlement);
    int cancel_all(Direction direction, uint32_t generation, unsigned timeout_ms, Settlement& settlement);
#endif

private:
#ifdef _WIN32
    int settle(unsigned command, bool tx, unsigned generation, unsigned timeout, Settlement& result);
#endif
    struct State;
    std::unique_ptr<State> _state;
};

}}} // namespace sdr::driver::u230
