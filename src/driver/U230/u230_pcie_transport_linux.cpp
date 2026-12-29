#include "u230_pcie_transport.hpp"
#include "sdr/api/U230ControlDevice.hpp"
#include <ant_pcie.h>

#include <cerrno>
#include <fcntl.h>
#include <stdexcept>
#include <string>
#include "u230_latency.hpp"
#include <sys/resource.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace sdr { namespace driver { namespace u230 {
namespace {

// Opt-in diagnosis of long calls across the Linux userspace/kernel boundary.
// Keep only the worst observation per operation, and print outside the hot path.
struct RingStall {
    const char* op;
    int64_t begin = 0, duration = 0, cpu = 0;
    long voluntary = 0, preempted = 0;
    int result = 0;
    bool completed = false;
    static int64_t cpu_us(const rusage& r) {
        return (int64_t(r.ru_utime.tv_sec) + r.ru_stime.tv_sec)*1000000 +
               r.ru_utime.tv_usec + r.ru_stime.tv_usec;
    }
    template<class F> int measure(bool enabled, F call) {
        if (!enabled) return call();
        rusage a{}, b{};
        if (getrusage(RUSAGE_THREAD,&a)) return call();
        const auto start = monotonic_us();
        const int rc = call();
        const int error = errno;
        const auto dt = monotonic_us() - start;
        if (dt >= 2000 && dt > duration && !getrusage(RUSAGE_THREAD,&b)) {
            begin = start;
            duration = dt;
            cpu = cpu_us(b) - cpu_us(a);
            voluntary = b.ru_nvcsw - a.ru_nvcsw;
            preempted = b.ru_nivcsw - a.ru_nivcsw;
            result = rc ? error : 0;
        }
        errno = error;
        return rc;
    }
    void flush() {
        if (duration) {
            std::fprintf(stderr,"U230_RING_STALL op=%s begin_us=%lld wall_us=%lld cpu_us=%lld voluntary=%ld preempted=%ld errno=%d\n",
                op,(long long)begin,(long long)duration,(long long)cpu,voluntary,preempted,result);
            duration = 0;
        }
    }
};

class ExclusiveLease {
public:
    explicit ExclusiveLease(int fpga_id) {
        if (fpga_id < 0) throw std::invalid_argument("U230 FPGA ID must be nonnegative");
        const auto path = "/run/lock/iqtaxi-u230-" + std::to_string(fpga_id) + ".lock";
        // /run/lock is sticky. With fs.protected_regular, O_CREAT can
        // reject even root when a different user created the existing lock.
        // Reuse that inode without O_CREAT; never chmod someone else's file.
        constexpr int flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
        _fd = ::open(path.c_str(), flags | O_CREAT | O_EXCL, 0666);
        const bool created = _fd >= 0;
        if (!created && errno == EEXIST)
            _fd = ::open(path.c_str(), flags);
        if (_fd < 0) {
            const int error = errno;
            throw api::U230AccessError(error, "open U230 control lock " + path);
        }
        struct stat st{};
        const int rc = ::fstat(_fd, &st);
        if (rc || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
            const int error = rc ? errno : EINVAL;
            (void)::close(_fd);
            throw api::U230AccessError(error, "invalid U230 control lock " + path);
        }
        if (created) (void)::fchmod(_fd, 0666);
        if (::flock(_fd, LOCK_EX | LOCK_NB) != 0) {
            const int error = errno;
            (void)::close(_fd);
            throw api::U230AccessError(error, "U230 control device is busy");
        }
    }

    ~ExclusiveLease() {
        (void)::flock(_fd, LOCK_UN);
        (void)::close(_fd);
    }
    ExclusiveLease(const ExclusiveLease&) = delete;
    ExclusiveLease& operator=(const ExclusiveLease&) = delete;

private:
    int _fd;
};

struct FpgaCloser {
    void operator()(fpga_t* fpga) const noexcept { fpga_close(fpga); }
};

unsigned mapped_engine(PcieTransport::Direction direction)
{
    return direction == PcieTransport::Direction::Rx ? 2u : 3u; // SG C2H / H2C
}

} // namespace

struct PcieTransport::State {
    explicit State(int fpga_id) : lease(fpga_id) {
        errno = 0;
        fpga.reset(fpga_open(fpga_id));
        if (!fpga) {
            const int error = errno;
            throw api::U230AccessError(error, "open ant_pcie FPGA " + std::to_string(fpga_id));
        }
    }

    // Members are destroyed in reverse order: keep the lease across fpga_close,
    // including when IQTAXI fails its identity handshake during construction.
    // One producer per direction; REAP and SUBMIT use separate records.
    bool trace = [] {
        const char* flag = std::getenv("IQTAXI_U230_RING_TRACE");
        return flag && !std::strcmp(flag,"1");
    }();
    RingStall rx_submit{"rx_submit"}, tx_submit{"tx_submit"};
    RingStall rx_reap{"rx_reap"}, tx_reap{"tx_reap"};
    ~State() {
        rx_submit.flush(); tx_submit.flush(); rx_reap.flush(); tx_reap.flush();
    }
    ExclusiveLease lease;
    std::unique_ptr<fpga_t, FpgaCloser> fpga;
};

PcieTransport::PcieTransport(int fpga_id) : _state(std::make_unique<State>(fpga_id)) {}
PcieTransport::~PcieTransport() = default;

int PcieTransport::block_write(unsigned channel, unsigned* buffer, unsigned words, long long timeout_ms)
{
    return fpga_bl_h2c_ch(_state->fpga.get(), channel, buffer, words, timeout_ms);
}

int PcieTransport::block_read(unsigned channel, unsigned* buffer, unsigned words, long long timeout_ms)
{
    return fpga_bl_c2h_ch(_state->fpga.get(), channel, buffer, words, timeout_ms);
}

void* PcieTransport::map_dma(unsigned channel, Direction direction)
{
    return fpga_dma_buffer_map(_state->fpga.get(), channel, mapped_engine(direction));
}

int PcieTransport::transfer_mapped(unsigned channel, Direction direction, unsigned words, long long timeout_ms)
{
    return fpga_dma_ch_mapped(_state->fpga.get(), channel, mapped_engine(direction), words, timeout_ms);
}

uint32_t PcieTransport::max_ring_slots() noexcept { return V3PCIE_RING_MAX_SLOTS; }

int PcieTransport::ring_setup(Direction direction, unsigned channel, unsigned slots, unsigned slot_bytes)
{
    if (_state->trace) {
        auto& reap = direction == Direction::Rx ? _state->rx_reap : _state->tx_reap;
        reap.completed = false;
    }
    if (direction == Direction::Rx) return fpga_rx_ring_setup(_state->fpga.get(), channel, slots, slot_bytes);
    return fpga_tx_ring_setup(_state->fpga.get(), channel, slots, slot_bytes);
}

uint8_t* PcieTransport::ring_buffer(Direction direction, unsigned slot)
{
    auto* fpga = _state->fpga.get();
    return static_cast<uint8_t*>(direction == Direction::Rx ? fpga_rx_ring_buffer(fpga, slot)
                                                            : fpga_tx_ring_buffer(fpga, slot));
}

int PcieTransport::ring_submit(Direction direction, unsigned slot, unsigned words)
{
    auto& stats = direction == Direction::Rx ? _state->rx_submit : _state->tx_submit;
    return stats.measure(_state->trace,[&] {
        if (direction == Direction::Rx) return fpga_rx_ring_submit(_state->fpga.get(), slot, words);
        return fpga_tx_ring_submit(_state->fpga.get(), slot, words);
    });
}

int PcieTransport::ring_reap(Direction direction, Completion& completion, unsigned timeout_ms)
{
    auto* fpga = _state->fpga.get();
    fpga_rx_ring_req result{};
    auto& stats = direction == Direction::Rx ? _state->rx_reap : _state->tx_reap;
    // Exclude the deliberately long wait before a timed first sample.
    const int rc = stats.measure(_state->trace && stats.completed,[&] {
        return direction == Direction::Rx ? fpga_rx_ring_reap(fpga, &result, timeout_ms)
                                          : fpga_tx_ring_reap(fpga, &result, timeout_ms);
    });
    if (rc == 0 && _state->trace) stats.completed = true;
    if (rc == 0) completion = {result.slot, result.length_dw, result.error};
    return rc;
}

int PcieTransport::ring_close(Direction direction)
{
    if (direction == Direction::Rx) return fpga_rx_ring_close(_state->fpga.get());
    return fpga_tx_ring_close(_state->fpga.get());
}

int PcieTransport::rx_recovery_guard(bool acquire)
{
#ifdef IQTAXI_HAS_U230_RX_RECOVERY
    const int rc = fpga_rx_recovery_guard(_state->fpga.get(), acquire);
    if (rc != 0 && errno == ENOTTY) errno = EOPNOTSUPP;
    return rc;
#else
    (void)acquire;
    errno = EOPNOTSUPP;
    return -1;
#endif
}

#ifdef IQTAXI_HAS_U230_RX_STOP
int PcieTransport::rx_stop_query(Settlement& settlement)
{
    fpga_ring_cancel_req result{};
    const int rc = fpga_rx_ring_stop_query(_state->fpga.get(), &result);
    if (rc == 0) settlement = {result.generation, result.status, result.settled != 0};
    return rc;
}

int PcieTransport::rx_stop(uint32_t generation, unsigned timeout_ms, Settlement& settlement)
{
    fpga_ring_cancel_req result{};
    const int rc = fpga_rx_ring_stop(_state->fpga.get(), generation, timeout_ms, &result);
    if (rc == 0) settlement = {result.generation, result.status, result.settled != 0};
    return rc;
}
#endif

#ifdef IQTAXI_HAS_U230_CANCEL
int PcieTransport::cancel_query(Direction direction, Settlement& settlement)
{
    fpga_ring_cancel_req result{};
    const int rc = fpga_ring_cancel_query(_state->fpga.get(), direction == Direction::Tx ? 1u : 0u, &result);
    if (rc == 0) settlement = {result.generation, result.status, result.settled != 0};
    return rc;
}

int PcieTransport::cancel_all(Direction direction, uint32_t generation, unsigned timeout_ms, Settlement& settlement)
{
    fpga_ring_cancel_req result{};
    const int rc = fpga_ring_cancel_all(_state->fpga.get(), direction == Direction::Tx ? 1u : 0u,
                                        generation, timeout_ms, &result);
    if (rc == 0) settlement = {result.generation, result.status, result.settled != 0};
    return rc;
}
#endif

}}} // namespace sdr::driver::u230
