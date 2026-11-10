#include "sdr/api/U230ControlDevice.hpp"
#include "u230_control_protocol.hpp"
#include "u230_rx_dma_pump.hpp"
#include <atomic>
#ifndef U230_CONTROL_ONLY_TEST
#include "u230_ad9361_controller.hpp"
#endif
#include <v3pcie.h>

#include <array>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>

namespace sdr { namespace api {

namespace {

struct fpga_deleter {
    void operator()(fpga_t* value) const noexcept { fpga_close(value); }
};

[[noreturn]] void throw_errno(const std::string& action)
{
    throw std::system_error(errno, std::generic_category(), action);
}

uint32_t make_nonce()
{
    std::random_device random;
    const uint32_t value = (static_cast<uint32_t>(random()) << 16) ^
                           static_cast<uint32_t>(random());
    return value == 0 ? 1 : value;
}

bool is_local_register(uint32_t address)
{
    return address <= driver::u230::reg_response_count && (address & 3u) == 0;
}

} // namespace

class U230ControlDevice::Impl {
public:
    explicit Impl(int fpga_id)
        : _fpga_id(fpga_id), _fpga(nullptr, fpga_deleter{})
    {
        if (fpga_id < 0) throw std::invalid_argument("U230 FPGA ID must be nonnegative");
        acquire_lock();
        errno = 0;
        _fpga.reset(fpga_open(fpga_id));
        try {
            if (!_fpga) throw_errno("open v3pcie FPGA " + std::to_string(fpga_id));
            identify();
        } catch (...) {
            release_lock();
            throw;
        }
    }

    ~Impl()
    {
#ifndef U230_CONTROL_ONLY_TEST
        _ad9361.reset();
#endif
        release_lock();
    }

#ifndef U230_CONTROL_ONLY_TEST
    U230Ad9361Report initialize_ad9361(const U230Ad9361Options& options) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (_stream_active) throw std::runtime_error("RF initialization is busy during RX stream");
        if (!_ad9361) {
            driver::u230_register_io io;
            io.read_spi=[this](uint16_t a){return read_spi(a);};
            io.write_spi=[this](uint16_t a,uint8_t v){write_spi(a,v);};
            io.read_axi=[this](uint32_t a){return read_axi(a);};
            io.write_axi=[this](uint32_t a,uint32_t v){write_axi(a,v);};
            _ad9361=std::make_unique<driver::u230_ad9361_controller>(std::move(io));
        }
        return _ad9361->initialize(options);
    }
#endif
    std::vector<uint8_t> capture_rx0(uint32_t samples, uint32_t packet_bytes, uint32_t rate)
    {
        if (!samples || samples > 16384 || (samples & 3) || packet_bytes < 32 ||
            packet_bytes > 4096 || (packet_bytes & 15) || !rate || rate > 61440000)
            throw std::invalid_argument("invalid bounded RX0 capture configuration");
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (_stream_active || _iq_fault) throw std::runtime_error("IQ session faulted; inspect hardware/DMA before recovery");
        constexpr uint32_t base = driver::u230::axi_stream_base;
        auto read = [&](uint32_t a){ return read_axi(base+a); };
        auto write = [&](uint32_t a,uint32_t v){ write_axi(base+a,v); };
        if (read(0) != 1 || (read(4) & 0x103) != 0x103)
            throw std::runtime_error("bounded RX0/time capability unavailable in this FPGA image");
        auto command = [&](uint32_t opcode) {
            const auto before = read(0x40);
            write(0x3c,opcode);
            const auto expected = before+1;
            if (read(0x40) != expected) throw std::runtime_error("stream command sequence mismatch");
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
            while (read(0x44) != expected) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    _iq_fault=true;
                    throw std::runtime_error("radio command pending: ownership retained, command not cancelled");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if(read(0x48))throw std::runtime_error("radio rejected stream command");
        };
        const auto state=(read(8)>>4)&15;
        if(state!=0 && state!=7 && state!=8)
            throw std::runtime_error("previous capture/DMA must be drained before new capture");
        command(7); // Only idle, fully drained, or a pre-DMA capture fault can flush.
        write(0x10,1);write(0x18,packet_bytes);write(0x1c,rate);write(0x20,samples);write(0x24,0);
        const uint32_t packet_samples=(packet_bytes-16)/4;
        const uint32_t bytes=samples*4+16*((samples+packet_samples-1)/packet_samples);
        // Map before ARM. Coherent storage remains owned by the driver if a later DMA times out.
        void* mapped=fpga_dma_buffer_map(_fpga.get(),1,2);
        if(!mapped)throw_errno("map U230 ch1 SG C2H");
        command(1);
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
        for(;;) {
            const auto s=(read(8)>>4)&15;
            if(s==3)break; // Entire capture is now immutable; no partial DMA is submitted.
            if(s==8)throw std::runtime_error("RX sample continuity fault: "+std::to_string(read(0x0c)));
            if(std::chrono::steady_clock::now()>=deadline) {
                _iq_fault=true;
                throw std::runtime_error("capture incomplete; no DMA submitted; inspect radio clock/valid");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        errno=0;
        const int count=fpga_dma_ch_mapped(_fpga.get(),1,2,bytes/4,5000);
        if(count!=int(bytes/4)) {
            _iq_fault=true; // Do not unmap/reuse, flush, retry, or pretend this cancelled the active DMA.
            if(count<0)throw_errno("U230 ch1 SG C2H capture (ownership requires inspection)");
            throw std::runtime_error("short U230 IQ DMA completion");
        }
        std::vector<uint8_t> result(static_cast<uint8_t*>(mapped),static_cast<uint8_t*>(mapped)+bytes);
        if(((read(8)>>4)&15)!=7 || read(0x78)!=samples || read(0x0c)!=0)
            throw std::runtime_error("RX final state/sample count/error mismatch");
        command(7); // DMA really completed; buffer copy is complete.
        return result;
    }
    U230RxStreamReport receive_rx_stream(const U230RxStreamOptions& options,
                                         const U230RxPacketConsumer& consume)
    {
        driver::u230::validate_rx_stream_options(options);
        // 仅 setup/finish 持有控制锁。DMA 期间允许其他线程经 ch0 读取状态。
        std::unique_lock<std::recursive_mutex> guard(_transaction_mutex);
        if (_iq_fault || _stream_active) throw std::runtime_error("U230 IQ session busy/faulted");
        constexpr uint32_t base = driver::u230::axi_stream_base;
        const auto read = [&](uint32_t offset) { return read_axi(base+offset); };
        const auto write = [&](uint32_t offset,uint32_t value) { write_axi(base+offset,value); };
        if (read(0) != 2 || (read(4)&0x603) != 0x603)
            throw std::runtime_error("continuous RX ABI v2 unavailable in this FPGA image");
        const auto command = [&](uint32_t opcode) {
            const uint32_t expected = read(0x40)+1;
            write(0x3c,opcode);
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
            while (read(0x44) != expected) {
                if (std::chrono::steady_clock::now() >= deadline)
                    throw std::runtime_error("continuous RX command pending; not cancelled");
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            if (read(0x48)) throw std::runtime_error("continuous RX command rejected");
        };
        const auto state = (read(8)>>4)&15;
        if (state != 0 && state != 7) throw std::runtime_error("previous RX session must be drained or reset");
        void* mapped = fpga_dma_buffer_map(_fpga.get(),1,2);
        if (!mapped) throw_errno("map continuous U230 RX");
        _stream_active = true;
        try {
            _stream_internal_write = true;
            command(7);
            write(0x10,options.channel_mask);
            write(0x18,4096);
            write(0x1c,options.sample_rate_hz);
            write(0x20,options.packet_count);
            _stream_internal_write = false;
            guard.unlock();
            auto report = driver::u230::run_rx_dma_pump(options,mapped,
                [&](unsigned bytes) {
                    errno = 0;
                    const int count = fpga_dma_ch_mapped(_fpga.get(),1,2,bytes/4,5000);
                    return count < 0 ? count : count*4;
                },
                [&] {
                    std::lock_guard<std::recursive_mutex> lock(_transaction_mutex);
                    _stream_internal_write = true;
                    try { command(1); }
                    catch (...) { _stream_internal_write = false; throw; }
                    _stream_internal_write = false;
                }, consume);
            guard.lock();
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
            while (((read(8)>>4)&15) != 7) {
                if (read(0x0c) || std::chrono::steady_clock::now() >= deadline)
                    throw std::runtime_error("RX did not drain cleanly");
            }
            if (read(0x0c)) throw std::runtime_error("RX FPGA fault after DMA completion");
            _stream_internal_write = true;
            command(6);
            report.fpga_queue_high_water = read(0x68);
            if (read(0x78) != options.packet_count) throw std::runtime_error("RX committed packet count mismatch");
            command(7);
            _stream_internal_write = false;
            _stream_active = false;
            return report;
        } catch (...) {
            if (!guard.owns_lock()) guard.lock();
            _stream_internal_write = false;
            _stream_active = false;
            _iq_fault = true;
            // 不自动 STOP/FLUSH/重提或复用映射；超时后的活动 DMA 必须由诊断恢复流程处理。
            throw;
        }
    }

    void release_lock() noexcept
    {
        if (_lock_fd >= 0) {
            (void)::flock(_lock_fd, LOCK_UN);
            (void)::close(_lock_fd);
            _lock_fd = -1;
        }
    }

    const U230ControlInfo& info() const { return _info; }

    uint32_t peek(uint32_t address)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (!is_local_register(address)) {
            throw std::invalid_argument("U230 peek address is outside the documented LOCAL map");
        }
        driver::u230::request req{};
        req.target = driver::u230::target_local;
        req.opcode = driver::u230::opcode_read32;
        req.address = address;
        return transact(req).values[0];
    }

    void poke(uint32_t address, uint32_t value)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (address != driver::u230::reg_scratch) {
            throw std::invalid_argument("U230 poke is limited to the documented RW scratch register");
        }
        driver::u230::request req{};
        req.target = driver::u230::target_local;
        req.opcode = driver::u230::opcode_write32;
        req.address = address;
        req.args[0] = value;
        const auto result = transact(req).values[0];
        if (result != value) throw driver::u230::protocol_error("U230 scratch write echo mismatch");
    }

    uint8_t read_spi(uint16_t address)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (address > 0x3ff) throw std::invalid_argument("U230 SPI address must be in 0..0x3ff");
        require_capability(driver::u230::capability_spi, "SPI");
        driver::u230::request req{};
        req.target = driver::u230::target_spi;
        req.opcode = driver::u230::opcode_read32;
        req.address = address;
        const auto result = transact(req);
        validate_values(result, "SPI");
        if (result.values[0] > 0xff) protocol_failure("U230 SPI read value exceeds one byte");
        return static_cast<uint8_t>(result.values[0]);
    }

    void write_spi(uint16_t address, uint8_t value)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (_stream_active) throw std::runtime_error("RF writes are busy during RX stream");
        if (address > 0x3ff) throw std::invalid_argument("U230 SPI address must be in 0..0x3ff");
        require_capability(driver::u230::capability_spi, "SPI");
        driver::u230::request req{};
        req.target = driver::u230::target_spi;
        req.opcode = driver::u230::opcode_write32;
        req.address = address;
        req.args[0] = value;
        const auto result = transact(req);
        validate_values(result, "SPI");
        if (result.values[0] != value) protocol_failure("U230 SPI write echo mismatch");
    }

    uint32_t read_axi(uint32_t address)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        validate_axi_address(address);
        require_capability(driver::u230::capability_axi, "AXI");
        driver::u230::request req{};
        req.target = driver::u230::target_axi;
        req.opcode = driver::u230::opcode_read32;
        req.address = address;
        const auto result = transact(req);
        validate_values(result, "AXI");
        return result.values[0];
    }

    void write_axi(uint32_t address, uint32_t value)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (_stream_active && !_stream_internal_write) throw std::runtime_error("AXI writes are busy during RX stream");
        validate_axi_address(address);
        require_capability(driver::u230::capability_axi, "AXI");
        driver::u230::request req{};
        req.target = driver::u230::target_axi;
        req.opcode = driver::u230::opcode_write32;
        req.address = address;
        req.args[0] = value;
        const auto result = transact(req);
        validate_values(result, "AXI");
        if (result.values[0] != value) protocol_failure("U230 AXI write echo mismatch");
    }

private:
    void acquire_lock()
    {
        const std::string path = "/run/lock/iqtaxi-u230-" + std::to_string(_fpga_id) + ".lock";
        _lock_fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0666);
        if (_lock_fd < 0) throw_errno("open U230 control lock " + path);
        (void)::fchmod(_lock_fd, 0666);
        if (::flock(_lock_fd, LOCK_EX | LOCK_NB) != 0) {
            const int error = errno;
            (void)::close(_lock_fd);
            _lock_fd = -1;
            throw std::system_error(error, std::generic_category(), "U230 control device is busy");
        }
    }

    driver::u230::response transact(driver::u230::request req)
    {
        std::lock_guard<std::recursive_mutex> transaction_guard(_transaction_mutex);
        if (_poisoned) throw std::runtime_error("U230 control session is closed after a prior transport/protocol error");
        if (_next_seq == UINT32_MAX) throw std::runtime_error("U230 sequence space exhausted; reopen after verified reset");
        req.seq = ++_next_seq;
        const auto packet = driver::u230::encode_request(req);
        std::array<uint32_t, 8> tx{};
        std::array<uint32_t, 8> rx{};
        std::memcpy(tx.data(), packet.data(), packet.size());

        driver::u230::response response;
        try {
            errno = 0;
            const int sent = fpga_bl_h2c_ch(_fpga.get(), 0, tx.data(), 8, 5000);
            if (sent < 0) throw_errno("U230 ch0 H2C control request");
            if (sent != 8) throw std::runtime_error("U230 ch0 H2C returned a short DWORD count");

            errno = 0;
            const int received = fpga_bl_c2h_ch(_fpga.get(), 0, rx.data(), 8, 5000);
            if (received < 0) throw_errno("U230 ch0 C2H control response");
            if (received != 8) throw std::runtime_error("U230 ch0 C2H returned a short DWORD count");

            response = driver::u230::decode_response(
                reinterpret_cast<const uint8_t*>(rx.data()), packet.size(), req.seq,
                req.target, req.opcode);
        } catch (...) {
            _poisoned = true;
            throw;
        }
        if (response.status != driver::u230::status_ok) {
            throw U230RemoteError(response.status,
                "U230 returned remote status " + std::to_string(response.status));
        }
        return response;
    }

    void require_capability(uint32_t capability, const char* name) const
    {
        if ((_info.capabilities & capability) == 0) {
            throw std::runtime_error(std::string("U230 ") + name + " capability is unavailable");
        }
    }

    static void validate_axi_address(uint32_t address)
    {
        if ((address & 3u) != 0 ||
            !((address >= driver::u230::axi_ad9361_base && address <= driver::u230::axi_ad9361_last) ||
              (address >= driver::u230::axi_rf_base && address <= driver::u230::axi_rf_last) ||
              (address >= driver::u230::axi_stream_base && address <= driver::u230::axi_stream_last))) {
            throw std::invalid_argument("U230 AXI address must be aligned and within a documented 64 KiB window");
        }
    }

    void validate_values(const driver::u230::response& response, const char* target)
    {
        if (response.values[1] || response.values[2] || response.values[3]) {
            protocol_failure(std::string("U230 ") + target + " response has nonzero reserved values");
        }
    }

    [[noreturn]] void protocol_failure(const std::string& message)
    {
        _poisoned = true;
        throw driver::u230::protocol_error(message);
    }

    void identify()
    {
        driver::u230::request req{};
        req.target = driver::u230::target_sys;
        req.opcode = driver::u230::opcode_get_info;
        const uint32_t nonce = make_nonce();
        req.args[0] = nonce;
        const auto response = transact(req);
        if (response.values[0] != driver::u230::product_u230) {
            _poisoned = true;
            throw driver::u230::protocol_error("PCIe endpoint does not identify as U230");
        }
        if (response.values[3] != nonce) {
            _poisoned = true;
            throw driver::u230::protocol_error("U230 GET_INFO nonce mismatch");
        }
        if ((response.values[2] & (driver::u230::capability_control | driver::u230::capability_local)) !=
            (driver::u230::capability_control | driver::u230::capability_local)) {
            _poisoned = true;
            throw driver::u230::protocol_error("U230 control/LOCAL capability missing");
        }
        _info.build_id = response.values[1];
        _info.capabilities = response.values[2];
    }

    int _fpga_id;
    std::unique_ptr<fpga_t, fpga_deleter> _fpga;
    int _lock_fd = -1;
    uint32_t _next_seq = 0;
    bool _poisoned = false;
    bool _iq_fault = false;
    bool _stream_active = false;
    bool _stream_internal_write = false;
    std::recursive_mutex _transaction_mutex;
    U230ControlInfo _info{};
#ifndef U230_CONTROL_ONLY_TEST
    std::unique_ptr<driver::u230_ad9361_controller> _ad9361;
#endif
};

U230ControlDevice::U230ControlDevice(int fpga_id)
    : _impl(std::make_unique<Impl>(fpga_id))
{
}

U230ControlDevice::~U230ControlDevice() = default;
U230ControlDevice::U230ControlDevice(U230ControlDevice&&) noexcept = default;
U230ControlDevice& U230ControlDevice::operator=(U230ControlDevice&&) noexcept = default;

U230RxStreamReport U230ControlDevice::receiveRxStream(const U230RxStreamOptions& options, const U230RxPacketConsumer& consume)
{ return _impl->receive_rx_stream(options,consume); }

std::vector<uint8_t> U230ControlDevice::captureRx0(uint32_t samples,uint32_t packet_bytes,uint32_t rate) { return _impl->capture_rx0(samples,packet_bytes,rate); }
#ifndef U230_CONTROL_ONLY_TEST
U230Ad9361Report U230ControlDevice::initializeAd9361(const U230Ad9361Options& options) { return _impl->initialize_ad9361(options); }
#endif
const U230ControlInfo& U230ControlDevice::info() const { return _impl->info(); }
uint32_t U230ControlDevice::peek(uint32_t address) { return _impl->peek(address); }
void U230ControlDevice::poke(uint32_t address, uint32_t value) { _impl->poke(address, value); }
uint8_t U230ControlDevice::readSpi8(uint16_t address) { return _impl->read_spi(address); }
void U230ControlDevice::writeSpi8(uint16_t address, uint8_t value) { _impl->write_spi(address, value); }
uint32_t U230ControlDevice::readAxi32(uint32_t address) { return _impl->read_axi(address); }
void U230ControlDevice::writeAxi32(uint32_t address, uint32_t value) { _impl->write_axi(address, value); }

}} // namespace sdr::api
