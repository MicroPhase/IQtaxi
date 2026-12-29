#include "sdr/api/U230ControlDevice.hpp"
#include "u230_control_protocol.hpp"
#include "u230_pcie_transport.hpp"
#include "u230_rx_dma_pump.hpp"
#include "u230_tx_dma_pump.hpp"
#include "u230_stream_capabilities.hpp"
#include <atomic>
#ifndef U230_CONTROL_ONLY_TEST
#include "u230_ad9361_controller.hpp"
#endif

#include <array>
#include <algorithm>
#include <chrono>
#include <thread>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <sstream>
#include <system_error>

namespace sdr { namespace api {

namespace {

class rx_start_not_admitted : public std::invalid_argument {
public:
    using std::invalid_argument::invalid_argument;
};

using driver::u230::PcieTransport;
using Direction = PcieTransport::Direction;

bool trace_time()
{
    const auto* value = std::getenv("IQTAXI_U230_TIME_TRACE");
    return value && (!std::strcmp(value, "1") || !std::strcmp(value, "full"));
}

long long trace_ns()
{
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

// Capture the original failure before attempting any more control transfers.
struct DmaProgress {
    unsigned long long submitted = 0, reaped = 0;
    unsigned last_slot = 0;
    long long last_ns = 0;
    void complete(unsigned slot) {
        ++reaped;
        last_slot = slot;
        last_ns = trace_ns();
    }
    void failure(const char* direction, bool started, bool stopping) const noexcept {
        try { throw; }
        catch (const std::exception& e) {
            std::fprintf(stderr, "U230_%s_PRIMARY_FAILURE monotonic_ns=%lld started=%d stopping=%d "
                "submitted=%llu reaped=%llu last_slot=%u last_reap_ns=%lld cause=%s\n",
                direction, trace_ns(), started, stopping, submitted, reaped, last_slot, last_ns, e.what());
        } catch (...) {}
    }
};

constexpr uint32_t rx_feature_recovery = 0x8000;
constexpr uint32_t rx_format_ready = 0x1000;
constexpr uint32_t rx_state_fault = 8, rx_state_recovering = 9;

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

class
#if !defined(_WIN32)
    __attribute__((visibility("hidden")))
#endif
    U230ControlDevice::Impl {
public:
    explicit Impl(int fpga_id) : _pcie(fpga_id)
    {
        identify();
    }

    U230StreamCapabilities stream_capabilities() {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto bank = [&](uint32_t base) {
            std::array<uint32_t,2> value{};
            try { value[0]=read_axi(base);value[1]=read_axi(base+4); }
            catch(const U230RemoteError& error) {
                if(error.status()!=driver::u230::status_bad_address)throw;
                // Legacy image without this bank, not a transport failure.
                value={};
            }
            return value;
        };
        const auto rx=bank(0x44a20000),tx=bank(0x44a20100);
        return driver::u230::decode_stream_capabilities(rx[0],rx[1],tx[0],tx[1]);
    }

    U230DmaRingStatus dma_ring_status(bool transmit, uint32_t generation=0,
                                     std::chrono::milliseconds timeout=std::chrono::milliseconds(0)) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
#ifdef IQTAXI_HAS_U230_CANCEL
        PcieTransport::Settlement result{};
        const auto direction = transmit ? Direction::Tx : Direction::Rx;
        if (generation) {
            if(timeout.count()<1 || timeout.count()>60000)
                throw std::invalid_argument("U230 DMA cancellation timeout must be 1..60000 ms");
            if(_pcie.cancel_all(direction, generation,
                                   static_cast<unsigned>(timeout.count()), result))
                throw_errno("cancel U230 DMA ring (ownership retained on failure)");
        } else if(_pcie.cancel_query(direction, result)) {
            throw_errno("query U230 DMA ring cancellation ABI");
        }
        return {result.generation,result.status,result.settled};
#else
        (void)transmit;(void)generation;(void)timeout;
        throw std::system_error(EOPNOTSUPP,std::generic_category(),"U230 library lacks DMA cancellation ABI");
#endif
    }
    void abort_tx_boundary(std::chrono::milliseconds timeout) {
        if(timeout.count()<1 || timeout.count()>60000)
            throw std::invalid_argument("U230 TX abort timeout must be 1..60000 ms");
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        constexpr uint32_t base=0x44a20100;
        if(!(read_axi(base+4)&0x20))
            throw std::system_error(EOPNOTSUPP,std::generic_category(),"U230 bit lacks DAC-boundary ABORT");
        if(!(read_axi(base+8)&1))throw U230StateError("U230 TX is not active");
        const bool previous=_stream_internal_write;
        _stream_internal_write=true;
        try {write_axi(base+0x3c,2);}catch(...){_stream_internal_write=previous;throw;}
        _stream_internal_write=previous;
        const auto deadline=std::chrono::steady_clock::now()+timeout;
        while(!(read_axi(base+8)&0x20)) {
            if(std::chrono::steady_clock::now()>=deadline)
                throw std::runtime_error("U230 TX DAC-boundary ABORT timeout; DMA ownership retained");
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }

    void require_rf_idle(bool allow_owned_level_update = false) {
        if (_iq_fault || (!allow_owned_level_update && (_stream_active || _tx_active)))
            throw U230StateError("RF control requires both IQ directions idle and healthy");
        require_time_released();
        // Also reject stale FPGA state inherited from an earlier process.
        // A legacy image with no stream bank retains its previous behavior.
        const auto rx_version=read_axi(0x44a20000);
        if(rx_version>2) throw U230StateError("unknown RX stream ABI cannot prove RF idle");
        if(rx_version!=0) {
            const auto status=read_axi(0x44a20008);
            // A previous owner may have exited after RX faulted. STOP is
            // rejected in FAULT; only explicit DMA-guarded recovery is safe.
            if (rx_version == 2 && ((status >> 4) & 15u) == rx_state_fault) {
                const auto error = read_axi(0x44a2000c);
                const auto low = read_axi(0x44a2006c);
                const auto tick = (uint64_t(read_axi(0x44a20070)) << 32) | low;
                std::ostringstream message;
                message << "U230 RX FAULT: status=0x" << std::hex << status << std::dec
                        << " error=" << error;
                if (error == 1 && tick != 0) message << " (RX packet queue full)";
                message << " first_error_tick=" << tick
                        << "; recover RX with the DMA guard before RF control";
                throw U230StateError(message.str());
            }
            if (_stream_active) {
                if (((status >> 4) & 15) == 8 || read_axi(0x44a2000c))
                    throw U230StateError("U230 RX fault prevents online RF level control");
            } else {
                const auto pending = read_axi(0x44a20064);
                const auto error = read_axi(0x44a2000c);
                const auto state = (status >> 4) & 15u;
                if (state || (status & 0xbu) || pending || error) {
                    std::ostringstream reason;
                    reason << "RX must be stopped, drained and flushed before RF control: status=0x"
                           << std::hex << status << std::dec << " state=" << state
                           << " pending_packets=" << pending << " error=" << error;
                    throw U230StateError(reason.str());
                }
            }
        }
        require_tx_idle();
    }
    void require_tx_idle() {
        const auto tx_version=read_axi(0x44a20100);
        if(tx_version>2) throw U230StateError("unknown TX stream ABI cannot prove RF idle");
        if (tx_version != 0) {
            const auto status = read_axi(0x44a20108);
            if (_tx_active) {
                if ((status & (8 | 16)) || read_axi(0x44a2010c) || read_axi(0x44a20148))
                    throw U230StateError("U230 TX fault prevents online RF level control");
            } else if ((status & 0x1b) || read_axi(0x44a20178) || read_axi(0x44a2010c)) {
                throw U230StateError("TX must be stopped, drained and flushed before RF control");
            }
        }
    }
#ifndef U230_CONTROL_ONLY_TEST
    U230RfConfiguration get_rf_configuration() {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if(!_ad9361 || !_ad9361->initialized())
            throw U230StateError("initialize AD9361 before RF control");
        try {return _ad9361->read_rf_configuration();}
        catch(...) { invalidate_sample_time(); _initialized_rate_hz=0;throw; }
    }
    U230RfConfiguration configure_rf(const U230RfConfiguration& value, bool public_stream = false) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const bool live = public_stream || _stream_active || _tx_active;
        require_rf_idle(live);
        if(!_ad9361 || !_ad9361->initialized())
            throw U230StateError("initialize AD9361 before RF control");
        if (live) {
            // Keep AXI and public SPI writes blocked. Only SPI writes from the
            // owned no-OS controller are allowed during this locked operation.
            _rf_tuning = true;
            try {
                auto result = _ad9361->tune_rf(value);
                _rf_tuning = false;
                return result;
            } catch (...) {
                _rf_tuning = false;
                if (!_ad9361->initialized()) invalidate_sample_time();
                throw;
            }
        }
        try {
            const auto result=_ad9361->configure_rf(value);
            const bool changed = _initialized_rate_hz != result.sample_rate_hz;
            if (changed) invalidate_sample_time();
            _initialized_rate_hz=result.sample_rate_hz;
            // A restarted R1 stream needs a new epoch before DMA is armed.
            if (changed && _ad9361->is_r1()) set_sample_time_now(0);
            return result;
        } catch(const std::invalid_argument&) {throw;}
          catch(...) { invalidate_sample_time(); _initialized_rate_hz=0;throw; }
    }
    int32_t set_rx_gain(size_t channel, int32_t gain_db) {
        const auto address = driver::u230_ad9361_controller::rx_gain_register(channel);
        return set_rf_level({address, address, address}, [&]{ return _ad9361->set_rx_gain(channel, gain_db); });
    }
    uint32_t set_tx_attenuation(size_t channel, uint32_t attenuation_mdB) {
        const auto addresses = driver::u230_ad9361_controller::tx_attenuation_registers(channel);
        return set_rf_level(addresses, [&]{ return _ad9361->set_tx_attenuation(channel, attenuation_mdB); });
    }
    template<typename Update>
    auto set_rf_level(const std::array<uint16_t, 3>& addresses, Update update) -> decltype(update()) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (!_ad9361 || !_ad9361->initialized())
            throw U230StateError("initialize AD9361 before RF level control");
        require_rf_idle(true);
        // No other caller can acquire the transaction lock before the permit
        // is removed, including on readback or transport failure.
        _rf_level_write_addresses = addresses;
        try {
            const auto applied = update();
            _rf_level_write_addresses.reset();
            return applied;
        } catch (...) {
            _rf_level_write_addresses.reset();
            throw;
        }
    }
    U230RfStreamReport configure_rf_stream(const U230RfStreamOptions& options) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        require_rf_idle();
        if (!_ad9361 || !_ad9361->initialized())
            throw U230StateError("initialize AD9361 before configuring RF stream");
        return _ad9361->configure_rf_stream(options);
    }
    void enable_r1_tx(U230R1Route route) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        require_rf_idle();
        if (!_ad9361 || !_ad9361->initialized() || !driver::u230::valid_r1_rate(_initialized_rate_hz) ||
            !stream_capabilities().r1_duplex())
            throw U230StateError("R1 TX requires initialized duplex gateware");
        _ad9361->enable_r1_tx(route);
    }
    void mute_rf_tx() {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (_stream_active || _tx_active) throw std::runtime_error("stop both IQ directions before muting RF TX");
        if (!_ad9361) throw std::runtime_error("initialize AD9361 before muting RF TX");
        _ad9361->mute_rf_tx();
    }
    void require_r1_image() {
        const auto caps = stream_capabilities();
        if ((!caps.r1_rx_only() && !caps.r1_duplex()) || read_axi(0x44a2001c) != 122880000)
            throw U230StateError("physical 1R1T requires a matching 122.88 MS/s R1 image");
    }
    U230RxStreamReport probe_physical_1r1t(bool double_rate, bool capture = false) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        require_rf_idle();
        U230RxStreamReport result{};
        // Do not reconfigure RF or post DMA when running a normal image.
        if (capture && !double_rate) throw std::invalid_argument("R1 RX requires double rate");
        if (capture) require_r1_image();
        // Establish a known, muted reference before changing physical lanes.
        const U230Ad9361Options options{};
        initialize_ad9361(options, true);
        _initialized_rate_hz=0;
        invalidate_sample_time();
        std::exception_ptr failure;
        try {
            const auto r=_ad9361->probe_1r1t(options,double_rate);
            std::cout<<"U230_R1_PN_OK rx="<<r.sample_rate_hz<<" tx="<<r.tx_sample_rate_hz<<'\n';
            if (capture) {
                _ad9361->prepare_r1_rx_probe();
                if (r.sample_rate_hz != 122880000 || (read_axi(0x44a20008) & 0x1800u) != 0x1800u)
                    throw U230StateError("R1 ADC cadence or RX queue not ready");
                _initialized_rate_hz = r.sample_rate_hz;
                set_sample_time_now(0);
                U230RxStreamOptions rx{};
                rx.sample_rate_hz = r.sample_rate_hz;
                rx.packet_count = 4096;
                rx.packets_per_dma = 64;
                rx.queue_depth = 16;
                rx.timed_start = true;
                rx.start_tick = rx.sample_rate_hz / 4; // 250 ms after the new epoch
                // Check both components change over the capture. Sequence, byte
                // count, first tick and every timestamp are verified by the pump.
                uint32_t first = 0, changes = 0;
                bool seen = false;
                auto observe = [&](const uint8_t* data, size_t bytes) {
                    for (size_t i=0; i<bytes; i+=4096) {
                        const uint32_t word = driver::u230::iq_load_le(data+i+16,4);
                        if (!seen) { first=word; seen=true; }
                        changes |= first ^ word;
                    }
                };
                result = receive_rx_stream(rx, observe, {}, {}, {}, true, driver::u230::RxProfile::r1_probe);
                const uint64_t samples = uint64_t(rx.packet_count)*1020;
                if (result.samples_per_channel != samples || result.first_tick != rx.start_tick ||
                    result.last_tick != rx.start_tick+samples-1 || !(changes & 0xffffu) || !(changes >> 16))
                    throw std::runtime_error("R1 RX sample count/ticks or I/Q activity check failed");
            }
        } catch(...) { failure=std::current_exception(); }
        // Never change RF clocks while a failed DMA may still own mappings.
        if (capture && failure && (_rx_ring_owned || _iq_fault || _rx_fault || _poisoned)) {
            invalidate_sample_time();
            _initialized_rate_hz = 0;
            std::cerr<<"U230_R1_RESTORE_DEFERRED inspect DMA/source fault before RF reset\n";
            std::rethrow_exception(failure);
        }
        // Restore the RF profile after PN or a safely drained capture.
        try {
            initialize_ad9361(options, true);
            std::cout<<"U230_RESTORED_2R2T rate="<<_initialized_rate_hz<<'\n';
        } catch(const std::exception& e) {
            std::string msg=std::string("2R2T restoration failed: ")+e.what();
            if(failure) {
                try {std::rethrow_exception(failure);}
                catch(const std::exception& first) {msg+="; original: ";msg+=first.what();}
            }
            throw std::runtime_error(msg);
        }
        if(failure) std::rethrow_exception(failure);
        return result;
    }
    void select_format(bool single) {
        constexpr uint32_t address = 0x44a200a4;
        const auto deadline = control_clock::now() + std::chrono::milliseconds(250);
        auto wait_idle = [&] {
            for (;;) {
                const auto status = read_axi(address);
                if ((status & 0xa) == 8) return status;
                if (control_clock::now() >= deadline)
                    throw std::runtime_error("U230 physical mode: radio clock ACK or queue drain timeout");
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
        };
        if ((wait_idle() & 1u) != single) write_axi(address, single);
        const auto applied = wait_idle();
        const auto caps = stream_capabilities();
        if ((applied & 1u) != single || !caps.unified() || caps.r1_duplex() != single)
            throw std::runtime_error("U230 physical mode: RX/TX readback mismatch");
    }

    U230Ad9361Report initialize_ad9361(const U230Ad9361Options& options, bool reference = false,
                                     std::optional<U230PhysicalMode> mode = std::nullopt) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        require_rf_idle();
        if (!_ad9361) {
            driver::u230_register_io io;
            io.read_spi=[this](uint16_t a){return read_spi(a);};
            io.write_spi=[this](uint16_t a,uint8_t v){write_spi(a,v,true);};
            io.read_axi=[this](uint32_t a){return read_axi(a);};
            io.write_axi=[this](uint32_t a,uint32_t v){write_axi(a,v);};
            _ad9361=std::make_unique<driver::u230_ad9361_controller>(std::move(io));
        }
        // Only the internal reference calibration may run a 2R profile
        // on an R1 image. Reject incompatible rates before any RF writes.
        const auto streams = reference ? U230StreamCapabilities{} : stream_capabilities();
        (void)streams.sampleRateRange(); // reject inconsistent feature banks
        if (mode && (!streams.unified() ||
                     (*mode != U230PhysicalMode::Single && *mode != U230PhysicalMode::Dual)))
            throw std::invalid_argument("U230 physical mode requires a unified duplex image and a valid mode");
        const bool r1 = mode ? *mode == U230PhysicalMode::Single : streams.r1_rx();
        if (!r1 && options.sample_rate_hz > driver::u230::native_max_hz)
            throw std::invalid_argument("U230 rates above 61440000 Hz require an R1 image or Single mode");
        if (r1) {
            (void)driver::u230::r1_clock_plan(options.sample_rate_hz);
            if (!mode) require_r1_image();
            // The first diagnostic image passes PN and timestamp checks but
            // corrupts payload beats 0..63 and 128..191 in every packet.
            if (_info.build_id == 0x52315801u)
                throw U230StateError("U230 R1 image 52315801 corrupts IQ; load 52315802 or a fixed R1 image");
        }
        const auto previous_rate = _initialized_rate_hz;
        _initialized_rate_hz = 0;
        auto base = options;
        if (r1) base.sample_rate_hz = 61440000;
        U230Ad9361Report report{};
        try {
            report = _ad9361->initialize(base);
        } catch (const std::invalid_argument&) {
            // The controller validates the options before touching the radio.
            _initialized_rate_hz = previous_rate;
            throw;
        } catch (...) {
            invalidate_sample_time();
            if (mode) _ad9361.reset();
            throw;
        }
        try {
            // The initial 2R calibration supplies the recovered clock even
            // on a freshly programmed card. Both directions are muted/idle.
            if (mode) {
                invalidate_sample_time();
                select_format(r1);
                if (r1) require_r1_image();
            }
            if (r1) {
                invalidate_sample_time();
                report = _ad9361->start_r1_rx(base, options.sample_rate_hz);
                if ((read_axi(0x44a20008) & 0x1800u) != 0x1800u)
                    throw std::runtime_error("R1 ADC cadence or RX queue not ready");
            }
            invalidate_sample_time();
            _initialized_rate_hz = report.sample_rate_hz;
            if (mode) set_sample_time_now(0);
            return report;
        } catch (const std::exception& error) {
            // The base clock has changed. Even a state/argument rejection now
            // invalidates the old timebase and the device-level rate cache.
            _initialized_rate_hz = 0;
            invalidate_sample_time();
            if (mode) _ad9361.reset();
            throw std::runtime_error(std::string("U230 RF setup after calibration: ") + error.what());
        }
    }
#endif
    std::vector<uint8_t> capture_rx0(uint32_t samples, uint32_t packet_bytes, uint32_t rate)
    {
        if (!samples || samples > 16384 || (samples & 3) || packet_bytes < 32 ||
            packet_bytes > 4096 || (packet_bytes & 15) || !rate || rate > 61440000)
            throw std::invalid_argument("invalid bounded RX0 capture configuration");
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (_stream_active || _tx_active || _iq_fault) throw std::runtime_error("IQ session faulted; inspect hardware/DMA before recovery");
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
        void* mapped=_pcie.map_dma(1, Direction::Rx);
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
        const int count=_pcie.transfer_mapped(1, Direction::Rx, bytes/4, 5000);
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
    U230RxRecoveryReport recover_rx(std::chrono::milliseconds timeout)
    {
#ifndef IQTAXI_HAS_U230_RX_RECOVERY
        (void)timeout;
        throw std::system_error(EOPNOTSUPP, std::generic_category(), "libant_pcie lacks U230 RX recovery");
#else
        if (timeout.count() < 1 || timeout.count() > 60000)
            throw std::invalid_argument("U230 RX recovery timeout must be 1..60000 ms");
        std::lock_guard<std::recursive_mutex> lock(_transaction_mutex);
        if (_stream_active) throw U230StateError("wait for the current U230 RX call to exit before recovery");
        if (_iq_fault || _poisoned) throw U230StateError("RX recovery cannot clear a shared or unknown U230 fault");
        const auto deadline = control_clock::now() + timeout;
        constexpr uint32_t base = driver::u230::axi_stream_base;
        const auto read = [&](uint32_t offset) { return read_axi(base + offset, deadline); };
        const auto remaining = [&]() {
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - control_clock::now());
            if (left.count() <= 0)
                throw std::system_error(ETIMEDOUT, std::generic_category(), "U230 RX DMA settlement deadline");
            return static_cast<unsigned>(left.count());
        };
        if (read(0) != 2 || !(read(4) & rx_feature_recovery))
            throw std::system_error(EOPNOTSUPP, std::generic_category(), "U230 FPGA lacks RECOVER_RX");
        const uint32_t status = read(8);
        const uint32_t state = (status >> 4) & 15;
        if (!_rx_recovery && state != rx_state_fault && state != rx_state_recovering)
            throw U230StateError("U230 RECOVER_RX requires RX FAULT or a pending recovery");
        U230RxRecoveryReport report;
        if (_rx_recovery) report = _rx_recovery->report;
        else {
            report.status_before = status;
            report.error_code = read(0x0c);
            report.pending_packets = read(0x64);
            report.first_error_tick = read(0x6c);
            report.first_error_tick |= uint64_t(read(0x70)) << 32;
        }
        if (_rx_ring_owned) {
            PcieTransport::Settlement dma{};
            if (_pcie.cancel_query(Direction::Rx, dma)) throw_errno("query U230 RX recovery DMA generation");
            const uint32_t generation = dma.generation;
            if (_pcie.cancel_all(Direction::Rx, generation, remaining(), dma))
                throw_errno("settle U230 RX recovery DMA (buffers retained)");
            if (!dma.settled || dma.generation != generation || !(dma.status & 8))
                throw U230StateError("U230 RX recovery DMA did not prove matching quiescence");
            if (_pcie.ring_close(Direction::Rx)) throw_errno("close U230 RX recovery DMA");
            _rx_ring_owned = false;
        }
        if (_pcie.rx_recovery_guard(true)) throw_errno("acquire U230 RX recovery DMA guard");
        try {
            if (!_rx_recovery) {
                const uint32_t submitted = read(0x40);
                const bool join = state == rx_state_recovering;
                if (!join) {
                    struct RestoreWrite {
                        bool& flag;
                        bool previous;
                        ~RestoreWrite() { flag = previous; }
                    } restore{_stream_internal_write, _stream_internal_write};
                    _stream_internal_write = true;
                    write_axi(base + 0x3c, 9, deadline);
                }
                _rx_recovery = PendingRxRecovery{join ? submitted : submitted + 1u, report};
            }
            // Do not issue a CH0 transaction at the last instant just to poll
            // an RX ACK. A genuine CH0 transport timeout still poisons CH0.
            while (true) {
                if (control_clock::now() >= deadline)
                    throw std::system_error(ETIMEDOUT, std::generic_category(), "U230 RX recovery ACK pending; not cancelled");
                if (read(0x44) == _rx_recovery->sequence) break;
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            if (read(0x48) || (read(8) & 0x10ffu) != rx_format_ready || read(0x0c) || read(0x64))
                throw U230StateError("U230 RX recovery completed without clean RX format readiness");
        } catch (...) {
            if (_pcie.rx_recovery_guard(false)) _iq_fault = true;
            throw;
        }
        if (_pcie.rx_recovery_guard(false)) {
            _iq_fault = true;
            throw_errno("release U230 RX recovery DMA guard");
        }
        _rx_recovery.reset();
        _rx_fault = false;
        return report;
#endif
    }

#ifdef IQTAXI_HAS_U230_RX_RECOVERY
    bool flush_drained_rx()
    {
        constexpr auto base = driver::u230::axi_stream_base;
        const auto deadline = control_clock::now() + std::chrono::milliseconds(100);
        const auto read = [&](uint32_t offset) { return read_axi(base + offset, deadline); };
        if ((read(8) & 0xffu) != 0x74u || read(0x0c) || read(0x64)) return false;
        if (_pcie.rx_recovery_guard(true)) throw_errno("acquire U230 RX FLUSH DMA guard");
        const auto previous_write = _stream_internal_write;
        _stream_internal_write = true;
        try {
            const auto expected = read(0x40) + 1u;
            write_axi(base + 0x3c, 7, deadline);
            while (read(0x44) != expected) {
                if (control_clock::now() >= deadline) throw U230StateError("U230 RX FLUSH ACK pending");
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            if (read(0x48) || (read(8) & 0xffu) || read(0x0c) || read(0x64))
                throw U230StateError("U230 RX FLUSH did not establish idle");
        } catch (...) {
            _stream_internal_write = previous_write;
            if (_pcie.rx_recovery_guard(false)) _iq_fault = true;
            throw;
        }
        _stream_internal_write = previous_write;
        if (_pcie.rx_recovery_guard(false)) {
            _iq_fault = true;
            throw_errno("release U230 RX FLUSH DMA guard");
        }
        return true;
    }
#endif

    void prepare_rx_restart()
    {
        std::lock_guard<std::recursive_mutex> lock(_transaction_mutex);
        if (_iq_fault || _poisoned || _stream_active || _tx_active)
            throw U230StateError("U230 cannot verify idle streams after RX failure");
#ifdef IQTAXI_HAS_U230_RX_RECOVERY
        constexpr auto base = driver::u230::axi_stream_base;
        // An inherited state is meaningful only for the known RX CSR layout.
        // Never change RX while a peer or a pending clock command owns the board.
        const auto version = read_axi(base);
        if (version != 2 && (_rx_fault || _rx_recovery))
            throw U230StateError("RX recovery requires U230 RX CSR v2");
        if (version == 2) {
            const auto source_state = (read_axi(base + 8) >> 4) & 15u;
            if (_rx_fault || _rx_recovery || source_state == rx_state_recovering ||
                (source_state == rx_state_fault && read_axi(base + 0x0c))) {
                require_time_released();
                require_tx_idle();
                const auto report = recover_rx(std::chrono::seconds(1));
                std::fprintf(stderr, "U230_RX_RECOVERED status=0x%x error=%u pending_packets=%u first_error_tick=%llu\n",
                    report.status_before, report.error_code, report.pending_packets,
                    (unsigned long long)report.first_error_tick);
            } else if (source_state == 7u && !_rx_ring_owned) {
                require_time_released();
                require_tx_idle();
                if (flush_drained_rx()) std::fprintf(stderr, "U230_RX_FLUSHED drained=1\n");
            }
        }
#endif
        if (_rx_ring_owned) throw U230StateError("U230 RX ring still owned after RX failure");
        require_rf_idle();
    }

    U230RxStreamReport receive_rx_stream(const U230RxStreamOptions& options,
                                         const U230RxPacketConsumer& consume,
                                         const std::function<bool()>& should_stop = {},
                                         std::chrono::milliseconds stop_timeout = {},
                                         const std::function<void(U230RxTimebase)>& on_armed = {},
                                         bool capture_timebase = false,
                                         driver::u230::RxProfile profile = driver::u230::RxProfile::normal)
    {
        const bool open_ended = bool(should_stop);
        using driver::u230::RxProfile;
        if (open_ended && (stop_timeout.count() < 1 || stop_timeout.count() > 60000))
            throw std::invalid_argument("U230 RX stop timeout must be 1..60000 ms");
#ifndef IQTAXI_HAS_U230_RX_STOP
        if (open_ended)
            throw std::system_error(EOPNOTSUPP,std::generic_category(),"U230 library lacks RX STOP ABI");
#endif
        // 仅 setup/finish 持有控制锁。DMA 期间允许其他线程经 ch0 读取状态。
        std::unique_lock<std::recursive_mutex> guard(_transaction_mutex);
        if (_iq_fault || _rx_fault || _rx_recovery || _stream_active)
            throw std::runtime_error("U230 RX session busy/faulted");
        driver::u230::validate_peer_mode(options.channel_mask,options.sample_rate_hz,
                                         _tx_active,_tx_mask,_tx_rate_hz);
        if (_initialized_rate_hz && options.sample_rate_hz != _initialized_rate_hz)
            throw std::invalid_argument("RX sample rate differs from the initialized AD9361 rate");
        require_time_released();
        constexpr uint32_t base = driver::u230::axi_stream_base;
        const auto read = [&](uint32_t offset) { return read_axi(base+offset); };
        const auto write = [&](uint32_t offset,uint32_t value) { write_axi(base+offset,value); };
        if (read(0) != 2) throw std::runtime_error("continuous RX ABI v2 required");
        const auto features = read(4);
        const auto* live_rx = consume.target<driver::u230::LiveRxConsumer>();
        const bool drop_full = open_ended && live_rx && live_rx->drop_full;
        if (drop_full && !(features & 0x40000u))
            throw std::system_error(EOPNOTSUPP,std::generic_category(),
                "U230 elastic RX needs FPGA feature 0x40000");
        if (profile == RxProfile::normal && (features & 0x10000u)) profile = RxProfile::r1_stream;
        driver::u230::validate_rx_stream_options(options, open_ended, profile);
        if (profile == RxProfile::r1_stream && !r1_initialized(options.sample_rate_hz))
            throw U230StateError("initialize matching R1 RX before DMA");
        if (bool(features & 0x10000u) != (profile != RxProfile::normal))
            throw U230StateError("RX image/profile mismatch; R1 diagnostic is exclusive");
        if ((features&0x603) != 0x603)
            throw std::runtime_error("continuous RX ABI v2 unavailable in this FPGA image");
        const unsigned ring_depth = std::min(options.queue_depth, PcieTransport::max_ring_slots());
        if (open_ended) {
            if (!(read(4) & 0x4000))
                throw std::system_error(EOPNOTSUPP,std::generic_category(),"U230 FPGA lacks RX packet STOP");
            const auto capacity = read(0x74);
            const driver::u230::RxBatch batch(options,consume);
            // One slot may be held by the consumer when STOP is requested.
            const auto window = batch.min_packets(ring_depth-1);
            if (trace_time())
                std::fprintf(stderr, "U230_TIME rx_setup fifo_packets=%u batch=%u slots=%u rate=%u min_batch=%llu stop_window=%llu\n",
                             capacity,options.packets_per_dma,ring_depth,options.sample_rate_hz,
                             (unsigned long long)batch.min_packets(1),(unsigned long long)window);
            if (window <= capacity)
                throw std::invalid_argument("U230 RX DMA ring needs space for the FPGA queue and the last packet: "
                    "stop_window=" + std::to_string(window) + " required=" + std::to_string(uint64_t(capacity)+1) +
                    " packets; increase the RX batch or use a smaller FPGA queue");
        }
        if (options.timed_start) {
            if (!(read(4) & 0x2000))
                throw std::runtime_error("source-admitted timed RX unavailable in this FPGA image");
            const auto time = time_operation(1);
            if (capture_timebase && !valid_sample_time(time))
                throw std::invalid_argument("timed RX requires an anchored U230 timebase at the current sample rate");
            if (options.start_tick <= time.tick || options.start_tick-time.tick > uint64_t(options.sample_rate_hz)*4)
                throw std::invalid_argument("timed RX requires a future tick within four seconds");
            if (!open_ended)
                (void)driver::u230::checked_last_tick(options.start_tick,options.packet_count,
                    driver::u230::ticks_per_packet(options.channel_mask));
        }
#ifdef _WIN32
        using RxStopClock = std::chrono::steady_clock;
        RxStopClock::time_point stop_source_begin, stop_source_written, stop_source_acked;
        const auto stop_us = [](auto elapsed) {
            return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count());
        };
#endif
        const auto command_until = [&](uint32_t opcode, std::chrono::steady_clock::time_point deadline) {
#ifdef _WIN32
            if (opcode == 8) stop_source_begin = RxStopClock::now();
#endif
            const uint32_t expected = read(0x40)+1;
            write(0x3c,opcode);
#ifdef _WIN32
            if (opcode == 8) stop_source_written = RxStopClock::now();
#endif
            while (read(0x44) != expected) {
                if (std::chrono::steady_clock::now() >= deadline)
                    throw std::runtime_error("continuous RX command pending; not cancelled");
#ifdef _WIN32
                // A Windows sleep can exceed the FPGA's C2H stall watchdog
                // after STOP_PACKET has been accepted. Recheck its ACK promptly.
                if (opcode == 8) continue;
#endif
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            const auto completion = read(0x48);
#ifdef _WIN32
            if (opcode == 8) stop_source_acked = RxStopClock::now();
#endif
            if (completion == 2) throw rx_start_not_admitted("timed RX target reached before source admission");
            if (completion) throw std::runtime_error("continuous RX command rejected");
        };
        const auto command = [&](uint32_t opcode) {
            command_until(opcode,std::chrono::steady_clock::now()+std::chrono::milliseconds(100));
        };
        const auto state = (read(8)>>4)&15;
        if (state != 0 && state != 7) throw std::runtime_error("previous RX session must be drained or reset");
        _stream_internal_write = true;
        try {
            command(7);
            driver::u230::prepare_channel_mode(false,options.channel_mask,options.sample_rate_hz,
                _tx_active,_tx_mask,_tx_rate_hz,
                [&](uint32_t a) {
                    try {return read_axi(a);}
                    catch(const U230RemoteError& error) {
                        // RX-only legacy images have no TX bank. Only an exact
                        // BAD_ADDRESS capability response means absence; never
                        // suppress timeouts, AXI errors or mask readback errors.
                        if(a==0x44a20104 && error.status()==driver::u230::status_bad_address)return 0u;
                        throw;
                    }
                },[&](uint32_t a,uint32_t v){write_axi(a,v);});
        } catch (const std::invalid_argument&) { _stream_internal_write=false;throw; }
          catch (...) { _stream_internal_write=false;_iq_fault=true;throw; }
        _stream_internal_write = false;
        if (_pcie.ring_setup(Direction::Rx, 1, ring_depth, options.packets_per_dma*4096))
            throw_errno("setup queued U230 RX (FPGA queue ABI v1 required)");
        _rx_ring_owned = true;
        DmaProgress progress;
        bool started = false, stopping = false;
#ifdef IQTAXI_HAS_U230_RX_STOP
        PcieTransport::Settlement stop_status{};
        if (open_ended && _pcie.rx_stop_query(stop_status)) {
            const int error = errno;
            if (_pcie.ring_close(Direction::Rx)) _iq_fault = true;
            else _rx_ring_owned = false;
            throw std::system_error(error,std::generic_category(),"query U230 RX STOP ABI");
        }
        const uint32_t generation = stop_status.generation;
        unsigned posted = 0;
#endif
        _stream_active = true;
        _stream_rate_hz = options.sample_rate_hz;
        _stream_mask = options.channel_mask;
        try {
            _stream_internal_write = true;
            write(0x18,4096);
            // On R1 v2 this is a fixed profile tag, not a clock divider.
            // The radio counts actual AD9361 pairs; never relabel a sample.
            if (profile == RxProfile::normal) write(0x1c,options.sample_rate_hz);
            write(0x20,options.packet_count);
            if (features & 0x40000u) write(0x24,drop_full ? 1 : 0);
            if (options.timed_start) {
                write(0x28,static_cast<uint32_t>(options.start_tick));
                write(0x2c,static_cast<uint32_t>(options.start_tick >> 32));
            }
            _stream_internal_write = false;
            guard.unlock();
            auto reap_deadline = std::chrono::steady_clock::now()+std::chrono::seconds(5);
            bool trace_first_dma = trace_time();
            auto report = driver::u230::run_rx_queued_pump(options,
                [&](unsigned slot) { return _pcie.ring_buffer(Direction::Rx, slot); },
                [&](unsigned slot, unsigned bytes) {
                    if (_pcie.ring_submit(Direction::Rx, slot, bytes/4)) throw_errno("submit queued U230 RX");
                    ++progress.submitted;
#ifdef IQTAXI_HAS_U230_RX_STOP
                    if (!started) ++posted;
#endif
                },
                [&] {
                    PcieTransport::Completion completion{};
                    if (_pcie.ring_reap(Direction::Rx, completion, open_ended && !stopping ? 10 : 5000)) {
                        if (open_ended && !stopping && errno == ETIMEDOUT &&
                            std::chrono::steady_clock::now() < reap_deadline)
                            return driver::u230::QueuedRxCompletion{0,0,-EAGAIN};
                        throw_errno("reap queued U230 RX");
                    }
                    progress.complete(completion.slot);
                    if (trace_first_dma && !completion.error && completion.length_dw >= 4 && completion.slot < ring_depth) {
                        trace_first_dma = false;
                        const auto* bytes = _pcie.ring_buffer(Direction::Rx,completion.slot);
                        std::fprintf(stderr,"U230_TIME rx_dma first=%llu words=%u ns=%lld\n",
                            (unsigned long long)driver::u230::iq_load_le(bytes+8,8),completion.length_dw,trace_ns());
                    }
                    reap_deadline = std::chrono::steady_clock::now()+std::chrono::seconds(5);
                    return driver::u230::QueuedRxCompletion{completion.slot, completion.length_dw*4, completion.error};
                },
                [&] {
                    std::lock_guard<std::recursive_mutex> lock(_transaction_mutex);
                    U230RxTimebase timebase;
                    if ((capture_timebase || (open_ended && options.timed_start)) && require_time_released()) {
                        const auto time = time_operation(1);
                        timebase = {time.epoch, valid_sample_time(time) &&
                                               _initialized_rate_hz == options.sample_rate_hz};
                        if (trace_time())
                            std::fprintf(stderr,"U230_TIME rx_arm target=%llu now=%llu epoch=%u ns=%lld\n",
                                (unsigned long long)options.start_tick,(unsigned long long)time.tick,time.epoch,trace_ns());
                        if (options.timed_start && options.start_tick <= time.tick)
                            throw rx_start_not_admitted("timed RX target reached during DMA setup");
                    }
                    _stream_internal_write = true;
                    started = true; // A timeout may still leave the source armed.
                    try { command(options.timed_start ? 3 : 1); }
                    catch (...) { _stream_internal_write = false; throw; }
                    _stream_internal_write = false;
                    if (on_armed) on_armed(timebase);
                }, consume, should_stop, [&] {
#ifdef IQTAXI_HAS_U230_RX_STOP
                    const auto deadline = std::chrono::steady_clock::now()+stop_timeout;
                    {
                        std::lock_guard<std::recursive_mutex> lock(_transaction_mutex);
                        _stream_internal_write = true;
                        try { command_until(8,deadline); }
                        catch (...) { _stream_internal_write = false; throw; }
                        _stream_internal_write = false;
                    }
                    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline-std::chrono::steady_clock::now());
                    if (left.count() <= 0)
                        throw std::system_error(ETIMEDOUT,std::generic_category(),"U230 RX source STOP deadline");
#ifdef _WIN32
                    const auto settle_begin = RxStopClock::now();
#endif
                    if (_pcie.rx_stop(generation, static_cast<unsigned>(left.count()), stop_status))
                        throw_errno("settle U230 RX STOP (ownership retained on failure)");
#ifdef _WIN32
                    std::fprintf(stderr, "U230_RX_STOP source_write_us=%lld source_ack_us=%lld ack_to_ring_us=%lld ring_settle_us=%lld status=0x%x generation=%u\n",
                                 stop_us(stop_source_written-stop_source_begin), stop_us(stop_source_acked-stop_source_written),
                                 stop_us(settle_begin-stop_source_acked), stop_us(RxStopClock::now()-settle_begin),
                                 stop_status.status, generation);
#endif
                    if (!stop_status.settled || stop_status.generation != generation || !(stop_status.status & 0x20))
                        throw std::runtime_error("U230 RX STOP did not settle the matching drain generation");
                    stopping = true;
#endif
                }, profile);
            guard.lock();
            if (_pcie.ring_close(Direction::Rx)) throw_errno("close drained U230 RX ring");
            _rx_ring_owned = false;
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
            while (((read(8)>>4)&15) != 7) {
                if (read(0x0c) || std::chrono::steady_clock::now() >= deadline)
                    throw std::runtime_error("RX did not drain cleanly");
            }
            if (read(0x0c)) throw std::runtime_error("RX FPGA fault after DMA completion");
            _stream_internal_write = true;
            command(6);
            report.fpga_queue_high_water = read(0x68);
            if (read(0x78) != uint32_t(open_ended ? report.packets : options.packet_count))
                throw std::runtime_error("RX committed packet count mismatch");
            command(7);
            _stream_internal_write = false;
            _stream_active = false;
            return report;
        } catch (...) {
            const auto failure = std::current_exception();
            progress.failure("RX", started, stopping);
            if (!guard.owns_lock()) guard.lock();
#ifdef IQTAXI_HAS_U230_RX_STOP
            try { std::rethrow_exception(failure); }
            catch (const rx_start_not_admitted&) {
                if (open_ended) {
                    _stream_internal_write = false;
                    _stream_active = false;
                    try {
                        if (_pcie.cancel_all(Direction::Rx, generation, 100, stop_status))
                            throw_errno("settle U230 RX after late start");
                        if (!stop_status.settled || stop_status.generation != generation)
                            throw std::runtime_error("late U230 RX start did not settle the matching DMA ring");
                        for (unsigned slot = 0; slot < posted; ++slot) {
                            PcieTransport::Completion terminal{};
                            if (_pcie.ring_reap(Direction::Rx, terminal, 100)) throw_errno("reap late U230 RX slot");
                            if (terminal.slot != slot || terminal.error != -ECANCELED || terminal.length_dw)
                                throw std::runtime_error("unexpected DMA terminal after late U230 RX start");
                        }
                        if (_pcie.ring_close(Direction::Rx)) throw_errno("close late U230 RX ring");
                        _rx_ring_owned = false;
                    } catch (...) {
                        _iq_fault = true;
                        throw;
                    }
                    throw;
                }
            } catch (...) {}
            if (open_ended && !stopping && _rx_ring_owned) {
                _stream_internal_write = true;
                if (started) {
                    try {
                        const auto source_state = (read(8)>>4)&15;
                        if (source_state == 2 || source_state == 4) command(2);
                    } catch (...) {} // DMA recovery is separate from the source ACK.
                }
                (void)_pcie.cancel_all(Direction::Rx, generation, 100, stop_status);
            }
#else
            (void)started;
#endif
            _stream_internal_write = false;
            _stream_active = false;
            // Only a verified, direction-local source fault may be cleared
            // by RECOVER_RX. Do not clear a prior shared fault here or there.
            bool rx_source_fault = false;
#ifdef IQTAXI_HAS_U230_RX_RECOVERY
            if (!_poisoned) {
                try {
                    const auto rx_status = read(8);
                    const auto rx_error = read(0x0c);
                    rx_source_fault = ((rx_status >> 4) & 15) == rx_state_fault && rx_error != 0;
#ifdef _WIN32
                    if (rx_source_fault) {
                        const auto low = read(0x6c);
                        const auto first_error = low | (uint64_t(read(0x70)) << 32);
                        const auto tx_state = read_axi(base + 0x108);
                        const auto tx_packets = read_axi(base + 0x174);
                        std::fprintf(stderr, "U230_RX_FAULT rx_status=0x%x rx_error=%u tick=%llu tx_status=0x%x tx_packets=%u\n",
                                     rx_status, rx_error, static_cast<unsigned long long>(first_error), tx_state, tx_packets);
                    }
#endif
                }
                catch (...) {} // Unknown control/source state stays fail-closed.
            }
#endif
            // Close succeeds only after every DMA completion. EBUSY retains all
            // in-flight buffers and mappings; the session requires recovery.
            if (_rx_ring_owned && !_pcie.ring_close(Direction::Rx)) _rx_ring_owned = false;
            bool rx_flushed = false;
#if defined(_WIN32) && defined(IQTAXI_HAS_U230_RX_RECOVERY)
            // A failed STOP reap can leave a drained source and a released
            // DMA ring. Preserve the transfer error, but clear this stale source.
            if (started && !rx_source_fault && !_rx_ring_owned && !_iq_fault && !_poisoned) {
                try { rx_flushed = flush_drained_rx(); }
                catch (...) {} // Preserve the original stream error.
            }
#endif
            if (rx_source_fault) _rx_fault = true;
            else if (!rx_flushed) _iq_fault = true;
            throw;
        }
    }

    bool r1_initialized(uint32_t rate) const {
#ifndef U230_CONTROL_ONLY_TEST
        return _initialized_rate_hz == rate && _ad9361 && _ad9361->is_r1();
#else
        return false;
#endif
    }

    void validate_tx_profile(const U230TxStreamOptions& options, uint32_t version, uint32_t features) {
        const bool r1 = (features & 0x200u) != 0;
        if (!r1 && options.sample_rate_hz > driver::u230::native_max_hz)
            throw U230StateError("U230 TX rate and R1 gateware mismatch");
        if (!r1) return;
        driver::u230::validate_tx_grid(options.channel_mask, options.sample_rate_hz,
                                      options.first_tick ? options.first_tick : options.lead_ticks, true);
        if (!r1_initialized(options.sample_rate_hz) || version != 2 || !stream_capabilities().r1_duplex())
            throw U230StateError("initialize a matching R1 duplex image before TX DMA");
    }

    U230TxStreamReport transmit_tx_until_stopped(const U230TxStreamOptions& options,
            const std::function<bool()>& should_stop, std::chrono::milliseconds stop_timeout,
            const U230TxPayloadProducer& produce, const U230TxPacketSource& source = {})
    {
        if ((!source && (!should_stop || !produce)) || (source && (should_stop || produce)) ||
            options.packet_count || !options.use_queued_dma ||
            !options.packets_per_dma || options.packets_per_dma>1024 ||
            options.queue_depth<2 || options.queue_depth>16 ||
            !options.sample_rate_hz || (options.sample_rate_hz > 61440000 && !driver::u230::valid_r1_rate(options.sample_rate_hz)) ||
            stop_timeout.count()<1 || stop_timeout.count()>60000)
            throw std::invalid_argument("invalid U230 ordered TX options or STOP timeout");
#ifndef IQTAXI_HAS_U230_CANCEL
        throw std::system_error(EOPNOTSUPP,std::generic_category(),"U230 library lacks DMA cancellation ABI");
#else
        using clock=std::chrono::steady_clock;
        const bool timing = trace_time();
        const auto stamp = [timing] { return timing ? trace_ns() : 0LL; };
        const auto enter_ns = stamp();
        std::unique_lock<std::recursive_mutex> guard(_transaction_mutex);
        const auto locked_ns = stamp();
        if (_iq_fault || _tx_active) throw U230StateError("U230 TX busy/faulted");
        driver::u230::validate_peer_mode(options.channel_mask,options.sample_rate_hz,
                                         _stream_active,_stream_mask,_stream_rate_hz);
        if (_initialized_rate_hz && options.sample_rate_hz!=_initialized_rate_hz)
            throw std::invalid_argument("TX sample rate differs from initialized AD9361 rate");
        require_time_released();
        constexpr uint32_t base=0x44a20100;
        constexpr uint32_t busy=1, done=4, errors=0x18, muted=0x20, rejected=0x40;
        auto read=[&](uint32_t offset){return read_axi(base+offset);};
        auto write=[&](uint32_t offset,uint32_t value){
            const bool previous=_stream_internal_write;
            _stream_internal_write=true;
            try {write_axi(base+offset,value);} catch (...) {_stream_internal_write=previous;throw;}
            _stream_internal_write=previous;
        };
        auto check_deadline=[](clock::time_point deadline){
            if (clock::now()>=deadline)
                throw std::system_error(ETIMEDOUT,std::generic_category(),"U230 TX STOP deadline");
        };
        auto command=[&](uint32_t opcode,clock::time_point deadline){
            std::lock_guard<std::recursive_mutex> lock(_transaction_mutex);
            check_deadline(deadline);
            const auto seq=read(0x40)+1;
            write(0x3c,opcode);
            while (read(0x44)!=seq) check_deadline(deadline);
            check_deadline(deadline);
        };
        auto short_deadline=[] {return clock::now()+std::chrono::milliseconds(100);};
        constexpr uint32_t tx_completion_buffer = 0x80;
        const auto tx_features = read(4);
        const auto* live=source.target<driver::u230::LiveTxSource>();
        const bool elastic = live && live->idle_us;
        if (elastic && !(tx_features & 0x400u))
            throw std::system_error(EOPNOTSUPP,std::generic_category(),
                "U230 elastic TX needs FPGA feature 0x400 in the current mode");
        const bool monitor = (tx_features & 0x100u)!=0;
        const auto tx_version = read(0);
        validate_tx_profile(options, tx_version, tx_features);
        if (!driver::u230::supports_ordered_tx_stop(tx_version, tx_features))
            throw std::system_error(EOPNOTSUPP,std::generic_category(),"U230 FPGA lacks ordered TX EOB/STOP");
        if (read(8)&busy) throw U230StateError("previous U230 TX session must finish/recover");
        unsigned preload_packets=0;
#ifndef _WIN32
        const char* preload=std::getenv("IQTAXI_U230_RT_TX_PRELOAD");
        if (live && live->submit_ready && preload && !std::strcmp(preload,"1") &&
            !(tx_features & tx_completion_buffer) && read(0x7c)==32u*4080u)
            preload_packets=31;
#endif
        // Do not touch the TX source or the shared channel mode until the
        // host has acquired the ring. ENOMEM is then a retryable TX-only error.
        const auto ring_begin_ns = stamp();
        if (_pcie.ring_setup(Direction::Tx, 1, options.queue_depth, options.packets_per_dma*4096))
            throw_errno("setup U230 ordered TX queue");
        const auto ring_end_ns = stamp();
        bool ring_open=true, started=false;
        DmaProgress progress;
        uint32_t generation=0;
        unsigned outstanding=0;
        std::array<unsigned,16> pending_words{};
        _tx_active=true;
        _tx_mask=options.channel_mask;
        _tx_rate_hz=options.sample_rate_hz;
        auto reap=[&](std::chrono::milliseconds timeout){
            PcieTransport::Completion completion{};
            if (_pcie.ring_reap(Direction::Tx, completion, static_cast<unsigned>(timeout.count()))) {
                if (errno==ETIMEDOUT || errno==EAGAIN)
                    return driver::u230::QueuedTxCompletion{0,0,-EAGAIN};
                throw_errno("reap U230 ordered TX");
            }
            progress.complete(completion.slot);
            if (completion.slot>=options.queue_depth || !pending_words[completion.slot])
                throw U230StateError("U230 TX DMA terminal for unowned slot " + std::to_string(completion.slot));
            const auto submitted=pending_words[completion.slot];
            if (completion.error==-EAGAIN || completion.length_dw>submitted ||
                (!completion.error && completion.length_dw!=submitted))
                throw U230StateError("invalid U230 TX DMA terminal: slot=" + std::to_string(completion.slot) +
                    " length_dw=" + std::to_string(completion.length_dw) + " submitted_dw=" +
                    std::to_string(submitted) + " error=" + std::to_string(completion.error));
            pending_words[completion.slot]=0;
            --outstanding;
            return driver::u230::QueuedTxCompletion{completion.slot,completion.length_dw*4,completion.error};
        };
        auto close_ring=[&]{
            if (_pcie.ring_close(Direction::Tx)) throw_errno("release U230 TX ring");
            ring_open=false;
        };
        auto settle=[&](clock::time_point deadline, bool discard){
            check_deadline(deadline);
            const auto timeout=std::chrono::ceil<std::chrono::milliseconds>(deadline-clock::now()).count();
            PcieTransport::Settlement settlement{};
            if (!generation || timeout<=0 || _pcie.cancel_all(Direction::Tx, generation,
                static_cast<unsigned>(std::min<int64_t>(timeout,60000)), settlement)) {
                if (!generation) throw U230StateError("U230 ordered TX generation unknown");
                if (timeout<=0) check_deadline(deadline);
                throw_errno("settle U230 ordered TX ring");
            }
            if (settlement.generation!=generation || !settlement.settled || !(settlement.status&8))
                throw U230StateError("U230 ordered TX ring did not prove quiescence");
            while (outstanding) {
                check_deadline(deadline);
                const auto got=reap(std::chrono::milliseconds(1));
                if (got.error!=-EAGAIN && (!discard || (got.error && got.error!=-ECANCELED)))
                    throw U230StateError("unexpected U230 ordered TX terminal after settlement");
            }
            check_deadline(deadline);
            close_ring();
        };
        auto* history = _tx_history.enabled() && driver::u230::latency_enabled() ? &_tx_history : nullptr;
        if (history) history->reset();
        const auto snapshot_before_cleanup=[&]() noexcept {
            try {
                std::unique_lock<std::recursive_mutex> lock(_transaction_mutex,std::try_to_lock);
                if (!lock.owns_lock()) throw U230StateError("control path busy");
                const auto deadline=short_deadline();
                const auto sample=[&](uint32_t offset){return read_axi(base+offset,deadline);};
                const auto parser=sample(0x0c), status=sample(8);
                std::ostringstream detail;
                detail << "U230_TX_PRE_CLEANUP status=0x" << std::hex << status
                       << " parser=0x" << parser << std::dec;
                try {
                    // Do not overwrite an unacknowledged STOP or snapshot.
                    if (status&2) throw U230StateError("mailbox pending");
                    const auto seq=sample(0x40)+1;
                    const bool previous=_stream_internal_write;
                    _stream_internal_write=true;
                    try {write_axi(base+0x3c,6,deadline);}
                    catch (...) {_stream_internal_write=previous;throw;}
                    _stream_internal_write=previous;
                    while (sample(0x44)!=seq) {
                        if (clock::now()>=deadline) throw U230StateError("snapshot ACK timeout");
                        std::this_thread::sleep_for(std::chrono::microseconds(50));
                    }
                    const auto wide=[&](uint32_t low,uint32_t high) {
                        const uint64_t lo=sample(low);
                        return lo | (uint64_t(sample(high))<<32);
                    };
                    const auto player = sample(0x48);
                    detail << " player=" << player << " played=" << wide(0x60,0x80)
                           << " first_tick=" << wide(0x64,0x68) << " last_tick=" << wide(0x6c,0x70);
                    const auto tick = wide(0x88,0x8c), target = wide(0x90,0x94);
                    const auto flags = sample(0x84), reader = sample(0x98);
                    detail << " fault_tick=" << tick << " fault_target=" << target
                           << " fault_flags=0x" << std::hex << flags << " reader_status=0x" << reader;
                    if (flags & 0x80000000u) {
                        const char* wait = "unknown";
                        if (monitor) {
                            const auto bus=sample(0xa0);
                            if (bus & 0x80000000u) {
                                const auto tail=wide(0xa4,0xa8);
                                detail << " bus_fault=0x" << bus << std::dec << " tail_tick=" << tail
                                       << " wait_start_cycle=" << sample(0xac) << " wait_end_cycle=" << sample(0xb0)
                                       << " wait_cycles_mod32=" << sample(0xb4) << " stall_cycles_mod32=" << sample(0xb8);
                                if (player==2 && (bus & 0x40000000u) && tail==tick) wait="1";
                            }
                        } else if (reader & (1u<<29)) {
                            wait=(reader & (1u<<28)) ? "1" : "0";
                        }
                        detail << " target_valid=" << (flags & 1) << " wait_successor=" << wait;
                        if (history && player == 1 && (flags & 1))
                            history->print("late_target",target);
                        if (history && player == 2) {
                            history->print("missing",tick);
                            // A guarded tail needs a successor or EOB. Inspect the
                            // adjacent DMA even on legacy images lacking bit 29.
                            const uint64_t stride = (tx_features & 0x200u) ? 2 : 1;
                            if (tick <= UINT64_MAX-stride && history->find(tick) != history->find(tick+stride))
                                history->print("next",tick+stride);
                        }
                    }
                } catch (const std::exception& e) {detail << " snapshot_failed=" << e.what();}
                std::fprintf(stderr,"%s\n",detail.str().c_str());
            } catch (const std::exception& e) {
                std::fprintf(stderr,"U230_TX_PRE_CLEANUP snapshot_failed=%s\n",e.what());
            } catch (...) {}
        };
#ifdef _WIN32
        struct StartupSubmit {
            unsigned bytes;
            clock::duration offset, elapsed;
            driver::u230::WindowsIoctlTiming ioctl;
        };
        std::array<StartupSubmit, 2> startup_submits{};
        unsigned startup_count = 0;
        uint64_t startup_tick = 0;
        const auto log_startup = [&] {
            const auto us = [](auto value) {
                return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(value).count());
            };
            for (unsigned i = 0; i < startup_count; ++i) {
                const auto& submit = startup_submits[i];
                std::fprintf(stderr, "U230_TX_STARTUP submit=%u bytes=%u first_tick=%llu offset_us=%lld ioctl_us=%lld call_us=%lld wait_us=%lld pending=%d\n",
                             i + 1, submit.bytes, static_cast<unsigned long long>(startup_tick),
                             us(submit.offset), us(submit.elapsed), us(submit.ioctl.submit),
                             us(submit.ioctl.wait), submit.ioctl.pending);
            }
        };
#endif
        try {
            command(7,short_deadline());
            const auto flush_end_ns = stamp();
            try {
                driver::u230::prepare_channel_mode(true,options.channel_mask,options.sample_rate_hz,
                    _stream_active,_stream_mask,_stream_rate_hz,
                    [&](uint32_t address){return read_axi(address);},
                    [&](uint32_t address,uint32_t value){write(address-base,value);});
            } catch (const std::invalid_argument&) {throw;}
              catch (...) {_iq_fault=true;throw;}
            generation=dma_ring_status(true).generation;
            if (!generation) throw U230StateError("U230 TX ring has no active generation");
            write(0x20,0);
            if (tx_features & 0x400u) write(0x24,elastic ? 1 : 0);
            const auto snapshot_begin_ns = stamp();
            const auto sample=driver::u230::tx_launch_sample(options.first_tick,options.sample_rate_hz,[&]{
                const auto begin=clock::now();
                command(6,short_deadline());
                const uint64_t tick=uint64_t(read(0x50)) | (uint64_t(read(0x54))<<32);
                const auto end=clock::now();
                if (timing && options.first_tick && (tick>=options.first_tick ||
                    end>=driver::u230::checked_startup_deadline(begin,options.first_tick-tick,options.sample_rate_hz)))
                    std::fprintf(stderr,"U230_TX_CLOCK_WINDOW target=%llu tick=%llu elapsed_us=%lld\n",
                        (unsigned long long)options.first_tick,(unsigned long long)tick,
                        (long long)std::chrono::duration_cast<std::chrono::microseconds>(end-begin).count());
                return driver::u230::TxClockSample{tick,begin,end};
            });
            const auto now=sample.tick;
            const auto before=sample.before, after=sample.after;
            if (!options.first_tick && options.lead_ticks>UINT64_MAX-now)
                throw std::invalid_argument("TX lead crosses the 64-bit timestamp wrap");
            const auto first=options.first_tick ? options.first_tick : now+options.lead_ticks;
            // Keep one record per launch. No per-packet logging or extra control transactions.
            if (timing)
                std::fprintf(stderr,"U230_TIME tx_launch target=%llu now=%llu batch=%u ns=%lld"
                    " enter_ns=%lld locked_ns=%lld ring_begin_ns=%lld ring_end_ns=%lld"
                    " flush_end_ns=%lld snapshot_begin_ns=%lld\n",
                    (unsigned long long)first,(unsigned long long)now,options.packets_per_dma,stamp(),
                    enter_ns,locked_ns,ring_begin_ns,ring_end_ns,flush_end_ns,snapshot_begin_ns);
            if (first<=now) throw std::invalid_argument(
                "TX first timestamp is not in the future: requested=" + std::to_string(first) +
                " current=" + std::to_string(now) + " rate=" + std::to_string(options.sample_rate_hz) +
                " explicit=" + std::to_string(options.first_tick != 0));
            const auto launch=driver::u230::checked_startup_deadline(before+(after-before)/2,
                                                  first-now,options.sample_rate_hz);
            guard.unlock();
#ifdef _WIN32
            startup_tick = first;
#endif
            std::function<uint32_t()> player_status;
            const auto* watch = std::getenv("IQTAXI_U230_TX_WATCH");
            const bool feedback=live && live->policy==driver::u230::TxPolicy::feedback;
            if ((watch && !std::strcmp(watch, "1")) || (monitor && feedback)) {
                player_status = [&] { return read_axi(base+(monitor ? 0x9c : 8), short_deadline()); };
            }
            auto result=driver::u230::run_tx_ordered_pump(options,first,launch,stop_timeout,
                [&](unsigned slot){return _pcie.ring_buffer(Direction::Tx, slot);},
                [&](unsigned slot,unsigned bytes){
                    if (slot>=options.queue_depth || pending_words[slot])
                        throw U230StateError("U230 TX DMA submit for unavailable slot " + std::to_string(slot));
                    const auto words=bytes/4;
#ifdef _WIN32
                    auto* startup = startup_count < startup_submits.size() ? &startup_submits[startup_count] : nullptr;
                    const auto submit_begin = startup ? clock::now() : clock::time_point{};
                    if (_pcie.ring_submit(Direction::Tx, slot, words, startup ? &startup->ioctl : nullptr))
                        throw_errno("submit U230 ordered TX");
                    if (startup) {
                        startup->bytes = bytes;
                        startup->offset = submit_begin-launch;
                        startup->elapsed = clock::now()-submit_begin;
                        ++startup_count;
                    }
#else
                    if (_pcie.ring_submit(Direction::Tx, slot, words)) throw_errno("submit U230 ordered TX");
#endif
                    pending_words[slot]=words;
                    ++progress.submitted;
                    ++outstanding;
                },reap,[&]{started=true;command(1,short_deadline());},should_stop,
                [&](clock::time_point deadline,bool has_payload){
                    // The host estimate only avoids an extra mailbox round-trip during
                    // running STOP. The player decides any actual race with launch.
                    if (has_payload && clock::now()>=launch) return false;
                    command(8,deadline);
                    const auto status=read(8);
                    if ((status&errors) || bool(status&muted)==bool(status&rejected))
                        throw U230StateError("invalid U230 unstarted TX STOP acknowledgement");
                    return bool(status&muted);
                },produce,(tx_features & tx_completion_buffer) != 0,source,player_status,history,monitor,preload_packets,
                [&] {
                    std::lock_guard<std::recursive_mutex> lock(_transaction_mutex);
                    const auto begin=clock::now();
                    command(6,short_deadline());
                    const auto tick=uint64_t(read(0x50)) | (uint64_t(read(0x54))<<32);
                    return driver::u230::TxClockSample{tick,begin,clock::now()};
                });
            const auto deadline=result.deadline;
            auto& report=result.report;
            if (started) {
                uint32_t status;
                do {
                    check_deadline(deadline);
                    status=read(8);
                    if (status&errors) throw U230StateError("U230 TX parser/player fault at STOP");
                    if (status&(result.unstarted ? muted : done)) break;
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                } while (true);
                command(6,deadline);
                const uint64_t count=uint64_t(read(0x60)) | (uint64_t(read(0x80))<<32);
                const uint64_t played_first=uint64_t(read(0x64)) | (uint64_t(read(0x68))<<32);
                const uint64_t played_last=uint64_t(read(0x6c)) | (uint64_t(read(0x70))<<32);
                const bool valid_last = elastic ? played_last>=report.last_tick : played_last==report.last_tick;
                if (read(0x48) || read(0x0c) || count!=report.samples_per_channel ||
                    played_first!=report.first_tick || !valid_last ||
                    (!result.unstarted && read(0x74)!=report.packets))
                    throw U230StateError("U230 TX STOP DAC snapshot does not match sealed prefix");
                if (elastic) {
                    std::fprintf(stderr,"U230_TX_CONTINUITY elastic played=%llu zero_fill_samples=%llu first=%llu last=%llu\n",
                        (unsigned long long)count,(unsigned long long)(played_last-report.last_tick),
                        (unsigned long long)played_first,(unsigned long long)played_last);
                    report.last_tick=played_last;
                }
            }
            if (live && (player_status || feedback))
                std::fprintf(stderr,"U230_TX_POLICY active=%s monitor=%u dma_count=%llu samples=%llu\n",
                    feedback && monitor ? "feedback" : live->take_ready ? "batch" : "legacy",
                    unsigned(monitor),(unsigned long long)report.dma_count,(unsigned long long)report.samples_per_channel);
            settle(deadline,result.unstarted);
            if (started) command(7,deadline);
            check_deadline(deadline);
            guard.lock();
            _tx_active=false;
#ifdef _WIN32
            log_startup();
#endif
            return report;
        } catch (...) {
            const auto failure=std::current_exception();
            progress.failure("TX", started, false);
            if (guard.owns_lock()) guard.unlock();
#ifdef _WIN32
            log_startup();
#endif
            if (started) snapshot_before_cleanup();
            try {
                const auto deadline=clock::now()+std::chrono::seconds(1);
                if (started && (read(8)&busy) && !(read(8)&muted)) command(2,deadline);
                if (ring_open) {
                    // QUERY can fail for legacy drivers, but no request was
                    // accepted if the generation was never established.
                    if (!generation && !outstanding) close_ring();
                    else settle(deadline,true);
                }
                if (started && (read(8)&busy)) command(7,deadline);
            } catch (...) {
                guard.lock();
                _iq_fault=true;
                _tx_active=false;
                std::throw_with_nested(U230StateError("U230 TX cleanup failed; mappings must not be reused"));
            }
            guard.lock();
            _tx_active=false;
            std::rethrow_exception(failure);
        }
#endif
    }

    U230TxStreamReport transmit_tx_stream(const U230TxStreamOptions& options,
                                           const U230TxPayloadProducer& produce)
    {
        if (!produce || !options.packet_count || !options.packets_per_dma ||
            options.packets_per_dma > 1024 || options.queue_depth<2 || options.queue_depth>16 ||
            !driver::u230::valid_channel_mask(options.channel_mask) ||
            !options.sample_rate_hz || (options.sample_rate_hz > 61440000 && !driver::u230::valid_r1_rate(options.sample_rate_hz)))
            throw std::invalid_argument("invalid U230 TX options/producer");
        std::unique_lock<std::recursive_mutex> guard(_transaction_mutex);
        if (_iq_fault || _tx_active) throw std::runtime_error("U230 TX busy/faulted");
        driver::u230::validate_peer_mode(options.channel_mask,options.sample_rate_hz,
                                         _stream_active,_stream_mask,_stream_rate_hz);
        if (_initialized_rate_hz && options.sample_rate_hz != _initialized_rate_hz)
            throw std::invalid_argument("TX sample rate differs from the initialized AD9361 rate");
        require_time_released();
        constexpr uint32_t base = 0x44a20100;
        auto read = [&](uint32_t offset) { return read_axi(base+offset); };
        auto write = [&](uint32_t offset, uint32_t value) {
            std::lock_guard<std::recursive_mutex> transaction_guard(_transaction_mutex);
            _stream_internal_write = true;
            try { write_axi(base+offset,value); }
            catch (...) { _stream_internal_write = false; throw; }
            _stream_internal_write = false;
        };
        auto command = [&](uint32_t value) {
            const auto expected = read(0x40)+1;
            write(0x3c,value);
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
            while (read(0x44) != expected) {
                if (std::chrono::steady_clock::now() > deadline)
                    throw std::runtime_error("TX command acknowledgement timeout");
            }
        };
        const auto tx_csr_version = read(0);
        const auto tx_features = read(4);
        validate_tx_profile(options, tx_csr_version, tx_features);
        if ((tx_csr_version != 1 && tx_csr_version != 2) || (tx_features&7) != 7)
            throw std::runtime_error("timed TX FPGA capability unavailable");
        if (read(8)&1) throw std::runtime_error("previous TX session must finish/recover");
        command(7);
        try {
            driver::u230::prepare_channel_mode(true,options.channel_mask,options.sample_rate_hz,
                _stream_active,_stream_mask,_stream_rate_hz,
                [&](uint32_t a){return read_axi(a);},[&](uint32_t a,uint32_t v){write(a-base,v);});
        } catch (const std::invalid_argument&) { throw; }
          catch (...) { _iq_fault=true;throw; }
        auto* mapped = static_cast<uint8_t*>(_pcie.map_dma(1, Direction::Tx));
        if (!mapped) throw_errno("map U230 H2C SG buffer");
        // Precompute payload before enabling TX, so startup CPU work cannot
        // consume the future timestamp margin. Headers are stamped per DMA.
        const uint64_t ticks_per_packet = driver::u230::ticks_per_packet(options.channel_mask);
        const auto preload_packets = std::min({options.packet_count,options.packets_per_dma,32u});
        std::vector<uint8_t> payload(preload_packets*4096);
        for (unsigned p=0;p<preload_packets;++p)
            produce(payload.data()+p*4096+16,4080,p*ticks_per_packet);
        write(0x20,options.packet_count);
        const auto snapshot_begin = std::chrono::steady_clock::now();
        command(6);
        const uint64_t now = uint64_t(read(0x50)) | (uint64_t(read(0x54))<<32);
        const auto snapshot_end = std::chrono::steady_clock::now();
        U230TxStreamReport report;
        if (!options.first_tick && options.lead_ticks > UINT64_MAX-now)
            throw std::invalid_argument("TX lead crosses the 64-bit timestamp wrap");
        report.first_tick = options.first_tick ? options.first_tick : now+options.lead_ticks;
        report.last_tick = driver::u230::checked_last_tick(report.first_tick,options.packet_count,ticks_per_packet);
        if (report.first_tick <= now) throw std::invalid_argument("TX first timestamp is not in the future");
        const auto startup_deadline = driver::u230::checked_startup_deadline(
            snapshot_begin+(snapshot_end-snapshot_begin)/2,
            report.first_tick-now,options.sample_rate_hz);
        _tx_active = true;
        _tx_rate_hz = options.sample_rate_hz;
        _tx_mask = options.channel_mask;
        // Bounded history survives a failure; no per-batch logging in the hot path.
        struct TxBatchTiming {
            uint32_t first=0, packets=0;
            uint64_t fill_ns=0, gap_ns=0, dma_ns=0;
            int result=0;
        };
        std::array<TxBatchTiming,16> batch_history{};
        uint64_t batch_number=0;
        TxBatchTiming worst_gap;
        bool queue_setup=false;
        bool dma_ownership_uncertain=false;
        const char* host_phase="start";
        const auto ns_between=[](auto end, auto begin) {
            return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(end-begin).count());
        };
        try {
            if(options.use_queued_dma) {
                if(_pcie.ring_setup(Direction::Tx, 1, options.queue_depth, options.packets_per_dma*4096)==0)
                    queue_setup=true;
                else if(errno!=EOPNOTSUPP && errno!=ENOTTY)
                    throw_errno("setup queued U230 TX");
            }
            if(queue_setup) {
                host_phase="queued-pump";
                guard.unlock();
                dma_ownership_uncertain=true;
                report=driver::u230::run_tx_queued_pump(options,report.first_tick,
                    [&](unsigned slot) { return _pcie.ring_buffer(Direction::Tx, slot); },
                    [&](unsigned slot,unsigned bytes) {
                        if(_pcie.ring_submit(Direction::Tx, slot, bytes/4))throw_errno("submit queued U230 TX");
                    },
                    [&] {
                        PcieTransport::Completion completion{};
                        if(_pcie.ring_reap(Direction::Tx, completion, 5000))throw_errno("reap queued U230 TX");
                        return driver::u230::QueuedTxCompletion{completion.slot,completion.length_dw*4,completion.error};
                    },
                    [&] {
                        std::lock_guard<std::recursive_mutex> lock(_transaction_mutex);
                        command(1); // START precedes any accepted H2C payload.
                    },
                    [&] {
                        const auto spin_margin=std::chrono::microseconds(500);
                        if(std::chrono::steady_clock::now()+spin_margin<startup_deadline)
                            std::this_thread::sleep_until(startup_deadline-spin_margin);
                        while(std::chrono::steady_clock::now()<startup_deadline)
                            std::atomic_signal_fence(std::memory_order_seq_cst);
                    },produce);
                dma_ownership_uncertain=false;
                if(_pcie.ring_close(Direction::Tx))throw_errno("close drained U230 TX queue");
                queue_setup=false;
            } else {
                command(1); // Before H2C: a full queue must never block ch0 START.
                guard.unlock();
                auto previous_completion = std::chrono::steady_clock::now();
                for (uint32_t sent=0;sent<options.packet_count;) {
                    // Preload at most the packet RAM capacity. A large H2C DMA
                    // held until a distant future tick can block the shared PCIe
                    // tag-return path and therefore starve RX descriptor reads.
                    const auto batch_limit = sent ? options.packets_per_dma : std::min(options.packets_per_dma,32u);
                    const auto count = std::min(batch_limit,options.packet_count-sent);
                    auto& timing=batch_history[batch_number++ % batch_history.size()];
                    timing=TxBatchTiming{};timing.first=sent;timing.packets=count;
                    host_phase="fill";
                    const auto fill_begin=std::chrono::steady_clock::now();
                    for (unsigned p=0;p<count;++p) {
                        auto* packet = mapped+p*4096;
                        if (sent == 0) std::memcpy(packet+16,payload.data()+p*4096+16,4080);
                        else produce(packet+16,4080,(uint64_t(sent)+p)*ticks_per_packet);
                        driver::u230::encode_iq_header(packet,true,
                            {4096,0,uint16_t(sent+p),report.first_tick+(uint64_t(sent)+p)*ticks_per_packet});
                    }
                    timing.fill_ns=ns_between(std::chrono::steady_clock::now(),fill_begin);
                    report.max_fill_ns=std::max(report.max_fill_ns,timing.fill_ns);
                    if (report.dma_count == 1) {
                        const auto spin_margin = std::chrono::microseconds(500);
                        if (std::chrono::steady_clock::now()+spin_margin < startup_deadline)
                            std::this_thread::sleep_until(startup_deadline-spin_margin);
                        // Keep the final wakeup independent of scheduler latency.
                        while (std::chrono::steady_clock::now() < startup_deadline)
                            std::atomic_signal_fence(std::memory_order_seq_cst);
                    }
                    const auto submitted = std::chrono::steady_clock::now();
                    if (sent && report.dma_count != 1) report.max_reissue_gap_ns = std::max(report.max_reissue_gap_ns,
                        uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(submitted-previous_completion).count()));
                    timing.gap_ns=ns_between(submitted,previous_completion);
                    host_phase="dma";dma_ownership_uncertain=true;
                    const int result = _pcie.transfer_mapped(1, Direction::Tx, count*1024, 5000);
                    const int dma_errno=errno;
                    previous_completion = std::chrono::steady_clock::now();
                    timing.result=result;timing.dma_ns=ns_between(previous_completion,submitted);
                    report.max_dma_wait_ns=std::max(report.max_dma_wait_ns,timing.dma_ns);
                    if(sent && report.dma_count!=1 && timing.gap_ns>=worst_gap.gap_ns)worst_gap=timing;
                    dma_ownership_uncertain=result!=int(count*1024);
                    errno=dma_errno;
                    if (result < 0) throw_errno("U230 TX mapped H2C SG");
                    if (result != int(count*1024)) throw std::runtime_error("short U230 TX DMA completion");
                    sent += count;
                    report.packets += count;
                    report.bytes += uint64_t(count)*4096;
                    ++report.dma_count;

                }
            }
            host_phase="player-drain";
            guard.lock();
            const auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(2);
            while (!(read(8)&(4|8|16))) {
                if (std::chrono::steady_clock::now() > deadline)
                    throw std::runtime_error("TX player did not finish after final DMA");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            command(6);
            const uint64_t count = uint64_t(read(0x60)) | (uint64_t(read(0x80))<<32);
            if ((read(8)&(8|16)) || read(0x48) || read(0x0c) ||
                count != uint64_t(options.packet_count)*ticks_per_packet ||
                read(0x74) != options.packet_count)
                throw std::runtime_error("TX FPGA fault/count mismatch: player="+std::to_string(read(0x48))+
                    " parser="+std::to_string(read(0x0c))+" samples="+std::to_string(count));
            const uint64_t first = uint64_t(read(0x64)) | (uint64_t(read(0x68))<<32);
            const uint64_t last = uint64_t(read(0x6c)) | (uint64_t(read(0x70))<<32);
            if (first != report.first_tick || last != report.last_tick)
                throw std::runtime_error("TX scheduled timestamp mismatch");
            report.samples_per_channel = count;
            command(7);
            _tx_active = false;
            return report;
        } catch (...) {
            const auto failure=std::current_exception();
            if (!guard.owns_lock()) guard.lock();
            if(queue_setup && !dma_ownership_uncertain) (void)_pcie.ring_close(Direction::Tx);
            _tx_active = false;
            _iq_fault = true; // A DMA timeout does not cancel device ownership.
            std::ostringstream detail;
            detail << " TX_HOST phase=" << host_phase << " packets=" << report.packets
                   << " dma_count=" << report.dma_count
                   << " max_reissue_gap_ns=" << report.max_reissue_gap_ns
                   << " max_fill_ns=" << report.max_fill_ns
                   << " max_dma_wait_ns=" << report.max_dma_wait_ns
                   << " ownership_uncertain=" << dma_ownership_uncertain
                   << " worst_gap_first_packet=" << worst_gap.first
                   << " worst_gap_ns=" << worst_gap.gap_ns;
            const uint64_t begin=batch_number>batch_history.size() ? batch_number-batch_history.size() : 0;
            for(uint64_t n=begin;n<batch_number;++n) {
                const auto& b=batch_history[n%batch_history.size()];
                detail << " [batch_first=" << b.first << " count=" << b.packets
                       << " fill_ns=" << b.fill_ns << " gap_ns=" << b.gap_ns
                       << " dma_ns=" << b.dma_ns << " result=" << b.result << "]";
            }
            // No control recovery/FLUSH while a timed-out H2C may still own DMA
            // memory. For fully completed DMAs, preserve the player's context.
            if(!dma_ownership_uncertain) {
                try {
                    command(6);
                    detail << " TX_FPGA player=" << read(0x48) << " parser=" << read(0x0c)
                           << " packets_received=" << read(0x74) << " pending_packets=" << read(0x78);
                    if(tx_csr_version>=2) {
                        const auto flags=read(0x84),reader=read(0x98);
                        const uint64_t at=uint64_t(read(0x88)) | (uint64_t(read(0x8c))<<32);
                        const uint64_t target=uint64_t(read(0x90)) | (uint64_t(read(0x94))<<32);
                        detail << " fault_flags=0x" << std::hex << flags
                               << " reader_status=0x" << reader << std::dec
                               << " fault_tick=" << at << " fault_target=" << target;
                    }
                } catch(const std::exception& e) { detail << " snapshot_failed=" << e.what(); }
            }
            try { std::rethrow_exception(failure); }
            catch(const std::exception& e) { throw std::runtime_error(std::string(e.what())+detail.str()); }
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

    void write_spi(uint16_t address, uint8_t value, bool from_noos = false)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto permitted = _rf_level_write_addresses ?
            std::find(_rf_level_write_addresses->begin(), _rf_level_write_addresses->end(), address) !=
                _rf_level_write_addresses->end() :
            ((!_stream_active && !_tx_active) || (from_noos && _rf_tuning));
        if (!permitted)
            throw U230StateError("SPI write is not permitted in the current RF transaction");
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

    // Preserve older bitstreams: absent bank is not a time-service error, but
    // never swallow a transport/protocol failure or a busy new service.
    uint32_t time_csr_version()
    {
        if (!(_info.capabilities & driver::u230::capability_axi)) return 0;
        try { return read_axi(0x44a20200); }
        catch (const U230RemoteError& error) {
            if (error.status() == 4 || error.status() == 5) return 0;
            throw;
        }
    }

    bool require_time_released()
    {
        const auto version = time_csr_version();
        if (version == 0) return false;
        if (version != 1) throw std::runtime_error("unsupported U230 device-time ABI");
        const auto status = read_axi(0x44a20208);
        if (status & 3)
            throw U230StateError("U230 time command/PPS load pending; complete or cancel it first");
        return (status & 4) != 0;
    }

    uint32_t reference_caps() {
        if (read_axi(0x44a20300)!=1) throw std::runtime_error("U230 reference ABI 1 required");
        return read_axi(0x44a20304);
    }
    std::vector<U230ClockSource> clock_sources() {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto caps=reference_caps();std::vector<U230ClockSource> result;
        for(auto s:{U230ClockSource::Internal,U230ClockSource::GpsPps,U230ClockSource::ExternalPps,U230ClockSource::External10MHz}) {
            unsigned bit=s==U230ClockSource::GpsPps?2:s==U230ClockSource::ExternalPps?1:static_cast<unsigned>(s);
            if(caps&(1u<<bit))result.push_back(s);
        }
        return result;
    }
    std::vector<U230PpsSource> time_sources() {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if(read_axi(0x44a20200)!=1)throw std::runtime_error("U230 device-time ABI 1 required");
        const auto caps=read_axi(0x44a20204);std::vector<U230PpsSource> result{U230PpsSource::Disabled};
        if(caps&16)result.push_back(U230PpsSource::External);
        if(caps&32)result.push_back(U230PpsSource::Gps);
        if(caps&64)result.push_back(U230PpsSource::Internal);
        return result;
    }
    uint32_t reference_command(uint32_t command) {
        constexpr uint32_t base=0x44a20300;
        const auto sequence=read_axi(base+0x20)+1u;
        const bool previous=_stream_internal_write;_stream_internal_write=true;
        try {write_axi(base+0x1c,command);}catch(...){_stream_internal_write=previous;throw;}
        _stream_internal_write=previous;
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::milliseconds(100);
        try {
            while(read_axi(base+0x24)!=sequence) {
                if(std::chrono::steady_clock::now()>=deadline)throw std::runtime_error("U230 reference mailbox ACK timeout");
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        } catch(...) { _iq_fault=true;throw; }
        return read_axi(base+0x0c);
    }
    U230ReferenceStatus reference_status() {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        reference_caps();reference_command(1);U230ReferenceStatus s;
        constexpr uint32_t b=0x44a20300;const auto flags=read_axi(b+0x30),config=read_axi(b+0x34);
        s.generation=read_axi(b+0x0c);s.clock_source=static_cast<U230ClockSource>(config&3);
        s.mode=static_cast<U230ReferenceMode>((config>>2)&3);s.raw16=read_axi(b+0x38);
        s.period_cycles=read_axi(b+0x3c);s.frequency_error=static_cast<int32_t>(read_axi(b+0x40));
        s.phase_error=static_cast<int32_t>(read_axi(b+0x44));s.dac_updates=read_axi(b+0x48);s.reference_losses=read_axi(b+0x4c);
        s.reference_clock_alive=read_axi(b+8)&2;s.source_present=flags&1;s.enabled=flags&2;s.tracking=flags&4;
        s.control_locked=flags&8;s.holdover=flags&16;s.dac_code_known=flags&32;s.dac_saturated=flags&64;s.dac_busy=flags&128;
        return s;
    }
    uint32_t sync_source(const U230ReferenceConfig& c,U230PpsSource time_source) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto source=static_cast<uint32_t>(c.clock_source), mode=static_cast<uint32_t>(c.mode), ts=static_cast<uint32_t>(time_source);
        if(source>3 || mode>3 || ts>3 || !c.max_step || !c.lock_periods || c.min_raw16>c.raw16 || c.raw16>c.max_raw16 ||
           (source==0 && (mode==1 || mode==2)))throw std::invalid_argument("invalid U230 reference configuration");
        if(_stream_active || _tx_active || _iq_fault)throw std::runtime_error("reference changes require idle healthy IQ directions");
        const auto caps=reference_caps();const unsigned bit=source==1?2:source==2?1:source;
        if(!(caps&(1u<<bit)))throw std::runtime_error("selected U230 clock reference is not routed");
        const auto sources=time_sources();
        if(std::find(sources.begin(),sources.end(),time_source)==sources.end())throw std::runtime_error("selected U230 time source is not routed");
        if(read_axi(0x44a20208)!=4 || (read_axi(0x44a20308)&1))throw std::runtime_error("time armed, pending or not ready during reference change");
        constexpr uint32_t b=0x44a20300;
        for(const auto& setting:std::initializer_list<std::pair<uint32_t,uint32_t>>{
            {0x10,source},{0x14,mode},{0x18,c.raw16},{0x50,c.coarse_gain},{0x54,c.integral_gain},
            {0x58,c.proportional_gain},{0x5c,c.max_step},{0x60,c.min_raw16},{0x64,c.max_raw16},{0x68,c.lock_periods},{0x6c,ts}})
            write_axi(b+setting.first,setting.second);
        invalidate_sample_time();
        return reference_command(2);
    }
    uint32_t clock_source(U230ClockSource source) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto current = reference_status();
        auto generation = current.generation;
        if (current.clock_source != source) {
            U230ReferenceConfig config;
            config.clock_source = source;
            config.mode = source == U230ClockSource::Internal
                ? U230ReferenceMode::Disabled : U230ReferenceMode::Automatic;
            const auto time = time_operation(1);
            generation = sync_source(config, time.source);
            _pending_clock_epoch = time.epoch;
            if (reference_status().clock_source != source)
                throw std::runtime_error("U230 clock source readback mismatch");
        }
        if (_pending_clock_epoch) {
            // The FPGA gates strict starts after a reference commit until an
            // applied time load. Preserve the tick and any explicit re-time.
            const auto time = time_operation(1);
            if (time.epoch == *_pending_clock_epoch)
                time_operation(2, time.tick);
            _pending_clock_epoch.reset();
        }
        return generation;
    }
    uint32_t stream_sample_rate()
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        return _initialized_rate_hz;
    }

    bool valid_sample_time(const U230TimeSnapshot& time) const
    {
        return _initialized_rate_hz && _sample_time_epoch == time.epoch;
    }

    U230TimeSnapshot get_time_with_rate(bool& rate_valid)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto time = time_operation(1);
        rate_valid = valid_sample_time(time);
        return time;
    }

    void invalidate_sample_time()
    {
        _sample_time_epoch.reset();
        _sample_time_pending.reset();
    }

    void set_sample_time_now(uint64_t tick)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto applied = time_operation(2, tick);
        invalidate_sample_time();
        if (_initialized_rate_hz) _sample_time_epoch = applied.epoch;
    }

    U230TimeToken arm_time(uint64_t tick) {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        auto before=time_operation(1);
        if(!before.applied_record_supported)throw std::runtime_error("U230 persistent applied-time capability required");
        time_operation(3,tick);
        const U230TimeToken token{before.applied_count+1u,before.epoch+1u,tick};
        if (_initialized_rate_hz) _sample_time_pending = token;
        return token;
    }

    U230TimeSnapshot time_operation(uint32_t command, uint64_t target = 0,
                                    U230PpsSource source = U230PpsSource::Disabled)
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        constexpr uint32_t base = 0x44a20200;
        if (command == 5 && static_cast<uint32_t>(source) > 3)
            throw std::invalid_argument("U230 PPS source must be Disabled, External, Gps or Internal");
        if (command != 1 && (_stream_active || _tx_active || _iq_fault))
            throw std::runtime_error("time changes require both IQ directions idle and healthy");
        const auto read = [&](uint32_t offset) { return read_axi(base + offset); };
        if (time_csr_version() != 1)
            throw std::system_error(EOPNOTSUPP, std::generic_category(), "U230 device-time ABI 1 required");
        const uint32_t caps = read(4);
        const uint32_t required = command == 5 ? 1u : 1u << (command - 1);
        if (!(caps & required))
            throw std::system_error(EOPNOTSUPP, std::generic_category(), "U230 time operation unsupported");
        if (command == 5 && source != U230PpsSource::Disabled &&
            !(caps & (source == U230PpsSource::External ? 16u : source == U230PpsSource::Gps ? 32u : 64u)))
            throw std::runtime_error("selected U230 PPS input is not routed in this bitstream");
        const uint32_t status = read(8);
        if (status & 1) throw std::runtime_error("U230 time command already pending");
        if (command != 1 && command != 4 && (status & 2))
            throw std::runtime_error("cancel or complete armed PPS load before changing time/source");
        if (command != 1 && command != 4 && !(status & 4))
            throw std::runtime_error("U230 link time is not ready");
        struct WriteScope {
            bool& flag; bool previous;
            explicit WriteScope(bool& value):flag(value),previous(value){flag=true;}
            ~WriteScope(){flag=previous;}
        } internal(_stream_internal_write);
        if (command == 2 || command == 3) {
            write_axi(base+0x14, static_cast<uint32_t>(target));
            write_axi(base+0x18, static_cast<uint32_t>(target >> 32));
        }
        if (command == 5) write_axi(base+0x10, static_cast<uint32_t>(source));
        const uint32_t sequence = read(0x20) + 1u;
        write_axi(base+0x1c,command); // rejected CSR writes do not poison IQ
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        try {
            while (read(0x24) != sequence) {
                if (std::chrono::steady_clock::now() >= deadline)
                    throw std::runtime_error("U230 time mailbox ACK timeout (not PPS timeout)");
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
            if (read(0x28)) throw std::runtime_error("U230 time command completion failed");
            U230TimeSnapshot result;
            result.tick = uint64_t(read(0x30)) | (uint64_t(read(0x34)) << 32);
            result.epoch = read(0x38);
            result.last_pps_tick = uint64_t(read(0x3c)) | (uint64_t(read(0x40)) << 32);
            result.pps_count = read(0x44);
            const auto flags = read(0x48);
            result.armed = flags & 1; result.last_pps_valid = flags & 2;
            result.source = static_cast<U230PpsSource>((flags >> 2) & 3);
            result.external_level = flags & 16; result.gps_level = flags & 32;
            result.applied_record_supported = caps & 128;
            if(result.applied_record_supported) {
                result.applied_count=read(0x50);result.applied_tick=uint64_t(read(0x54))|(uint64_t(read(0x58))<<32);
                result.applied_epoch=read(0x5c);
            }
            result.external_pps_routed = caps & 16; result.gps_pps_routed = caps & 32;
            if (_sample_time_pending && result.applied_record_supported &&
                result.applied_count == _sample_time_pending->applied_count &&
                result.applied_epoch == _sample_time_pending->epoch &&
                result.applied_tick == _sample_time_pending->target_tick) {
                _sample_time_epoch = result.applied_epoch;
                _sample_time_pending.reset();
            }
            if (command == 4) _sample_time_pending.reset();
            return result;
        } catch (...) {
            // Accepted command with unknown completion/epoch must not let a
            // later stream start reuse an uncertain time domain.
            _iq_fault = true;
            throw;
        }
    }

    using control_clock=std::chrono::steady_clock;

    unsigned board_services_abi()
    {
        if (_board_services_abi) return _board_services_abi;
        if (!(_info.capabilities & driver::u230::capability_axi)) return 0;
        try {
            _board_services_abi = read_axi(0x44a20400);
        } catch (const U230RemoteError& error) {
            if (error.status() != driver::u230::status_bad_address &&
                error.status() != driver::u230::status_unsupported) throw;
        }
        return _board_services_abi;
    }

    template<size_t RequestWords, size_t ResponseWords>
    void flash_exchange(std::array<unsigned, RequestWords>& request,
                        std::array<unsigned, ResponseWords>& reply, long long timeout_ms)
    {
        constexpr unsigned channel = 2;
        constexpr uint32_t abi_magic = 0x00014655;
        if (_flash_fault)
            throw U230StateError("U230 CH2 completion uncertain; reset the FPGA transport before retrying");
        const auto check_dma = [&](int result, unsigned expected, const char* action) {
            if (result == static_cast<int>(expected)) return;
            _flash_fault = true;
            if (result < 0) throw_errno(action);
            throw std::runtime_error(std::string(action) + " returned a short transfer");
        };
        check_dma(_pcie.block_write(channel, request.data(), RequestWords, timeout_ms),
                  RequestWords, "send U230 Flash CH2 request");
        check_dma(_pcie.block_read(channel, reply.data(), ResponseWords, timeout_ms),
                  ResponseWords, "read U230 Flash CH2 response");
        if ((reply[0] & 0x00ffffff) != abi_magic || reply[1] != request[1]) {
            _flash_fault = true;
            throw std::runtime_error("U230 Flash CH2 response header mismatch");
        }
    }

    void check_flash_response(const std::array<unsigned, 4>& reply, uint32_t address, uint32_t length)
    {
        const unsigned status = reply[0] >> 24;
        if (reply[2] != address || reply[3] != (status == 0 ? length : 0u)) {
            _flash_fault = true;
            throw std::runtime_error("U230 Flash CH2 response range mismatch");
        }
        if (status != 0) {
            if (status == 5 || status == 6) _flash_fault = true;
            std::ostringstream message;
            message << "U230 Flash CH2 command at 0x" << std::hex << address
                    << " rejected with status " << std::dec << status;
            throw std::runtime_error(message.str());
        }
    }

    U230FlashRegion flash_write_region()
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto abi = board_services_abi();
        if (abi != 4) return {};
        std::array<unsigned, 4> request{{0x12014655, make_nonce(), 0, 0}}, reply{};
        flash_exchange(request, reply, 2500);
        if (reply[0] >> 24) check_flash_response(reply, 0, 0);
        if ((reply[2] & 4095) || (reply[3] & 4095) || reply[2] > reply[3] || reply[3] > (1u << 25)) {
            _flash_fault = true;
            throw std::runtime_error("U230 Flash CH2 invalid write region");
        }
        return {reply[2], reply[3]};
    }

    void program_flash(uint32_t address, const std::vector<uint8_t>& image)
    {
        constexpr uint32_t sector_size = 4096, page_size = 256;
        if (image.empty() || image.size() > (1u << 25) || (address & (sector_size - 1)))
            throw std::invalid_argument("U230 Flash image must start at a 4 KiB sector boundary");
        const uint32_t span = (uint32_t(image.size()) + sector_size - 1) & ~(sector_size - 1);
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        require_rf_idle();
        const auto region = flash_write_region();
        if (address < region.start || uint64_t(address) + span > region.limit)
            throw std::invalid_argument("U230 Flash image or erase padding falls outside the enabled write region");

        // Qualify the write command profile against the live JEDEC and SFDP tables.
        const auto id = read_flash(U230FlashRead::Jedec, 0, 3);
        if (id != std::vector<uint8_t>{0xc2, 0x20, 0x19})
            throw std::runtime_error("U230 Flash write profile requires JEDEC c22019");
        const auto sfdp = read_flash(U230FlashRead::Sfdp, 0, 512);
        const auto word = [&](size_t pos) {
            return uint32_t(sfdp[pos]) | (uint32_t(sfdp[pos + 1]) << 8) |
                   (uint32_t(sfdp[pos + 2]) << 16) | (uint32_t(sfdp[pos + 3]) << 24);
        };
        if (word(0) != 0x50444653 || sfdp[5] != 1 || sfdp[6] > 62)
            throw std::runtime_error("U230 Flash has an invalid SFDP header");
        unsigned basic = 0, instruction = 0;
        for (unsigned i = 0; i <= sfdp[6]; ++i) {
            const unsigned header = 8 + i * 8;
            const unsigned pointer = word(header + 4) & 0x00ffffff;
            const unsigned bytes = unsigned(sfdp[header + 3]) * 4;
            if (pointer < 8 || pointer > sfdp.size() || bytes > sfdp.size() - pointer) continue;
            if (sfdp[header + 7] != 0xff || sfdp[header + 2] != 1) continue;
            if (sfdp[header] == 0x00 && bytes >= 44) basic = pointer;
            if (sfdp[header] == 0x84 && bytes >= 8) instruction = pointer;
        }
        if (!basic || !instruction || word(basic + 4) != 0x0fffffff ||
            ((word(basic + 40) >> 4) & 0xf) != 8 || sfdp[basic + 28] != 12 ||
            (word(instruction) & 0x241) != 0x241 || sfdp[instruction + 4] != 0x21)
            throw std::runtime_error("U230 Flash SFDP does not match the 32 MiB/256 B/4 KiB write profile");

        std::vector<uint8_t> expected(sector_size);
        for (uint32_t offset = 0; offset < span; offset += sector_size) {
            const uint32_t sector = address + offset;
            std::fill(expected.begin(), expected.end(), 0xff);
            std::copy_n(image.begin() + offset, std::min<size_t>(sector_size, image.size() - offset), expected.begin());
            const auto before = read_flash(U230FlashRead::Address32, sector, sector_size);
            if (before == expected) continue;

            std::array<unsigned, 4> reply{};
            const bool erased = std::all_of(before.begin(), before.end(), [](uint8_t byte) { return byte == 0xff; });
            if (!erased) {
                std::array<unsigned, 4> erase{{0x10014655, make_nonce(), sector, sector_size}};
                flash_exchange(erase, reply, 5000);
                check_flash_response(reply, sector, sector_size);
            }
            for (uint32_t page = 0; page < sector_size; page += page_size) {
                const auto first = expected.begin() + page;
                if (std::all_of(first, first + page_size, [](uint8_t b) { return b == 0xff; })) continue;
                std::array<unsigned, 4 + page_size / 4> program{{0x11014655, make_nonce(), sector + page, page_size}};
                for (unsigned byte = 0; byte < page_size; ++byte)
                    program[4 + byte / 4] |= uint32_t(first[byte]) << (8 * (byte % 4));
                flash_exchange(program, reply, 5000);
                check_flash_response(reply, sector + page, page_size);
            }
            const auto actual = read_flash(U230FlashRead::Address32, sector, sector_size);
            const auto mismatch = std::mismatch(expected.begin(), expected.end(), actual.begin());
            if (mismatch.first != expected.end()) {
                _flash_fault = true;
                std::ostringstream message;
                message << "U230 Flash verify failed at 0x" << std::hex
                        << sector + (mismatch.first - expected.begin()) << ": expected 0x"
                        << unsigned(*mismatch.first) << ", read 0x" << unsigned(*mismatch.second);
                throw std::runtime_error(message.str());
            }
        }
    }

    U230GpsUart read_gps_uart(size_t max_bytes, bool clear_errors)
    {
        if (max_bytes > 512) throw std::invalid_argument("U230 GPS UART read is limited to 512 bytes");
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        constexpr uint32_t base = 0x44a20400;
        const auto abi = board_services_abi();
        if (abi < 1 || abi > 4)
            throw std::system_error(EOPNOTSUPP, std::generic_category(), "U230 GPS UART unavailable");
        if (clear_errors) write_axi(base + 4, 1);
        U230GpsUart result;
        result.bytes.reserve(max_bytes);
        for (size_t i = 0; i < max_bytes; ++i) {
            const auto data = read_axi(base + 8);
            if (!(data & 0x100)) break;
            result.bytes.push_back(uint8_t(data));
        }
        const auto status = read_axi(base + 4);
        result.overflow = status & 2;
        result.framing_error = status & 4;
        if (abi >= 2) result.pins = read_axi(base + 0x0c) & 3u;
        return result;
    }

    std::vector<uint8_t> read_flash(U230FlashRead operation, uint32_t address, uint32_t length)
    {
        constexpr unsigned header_dw = 4;
        constexpr unsigned response_dw = header_dw + 4096 / 4;
        constexpr uint32_t abi_magic = 0x00014655;
        constexpr long long timeout_ms = 2500;
        const uint64_t end = uint64_t(address) + length;
        bool valid_range = false;
        switch (operation) {
        case U230FlashRead::Jedec:
            valid_range = address == 0 && length == 3;
            break;
        case U230FlashRead::Sfdp:
        case U230FlashRead::Address24:
            valid_range = end <= (1u << 24);
            break;
        case U230FlashRead::Address32:
            valid_range = end <= (1u << 25);
            break;
        }
        if (!valid_range || length == 0 || length > 4096)
            throw std::invalid_argument("invalid U230 Flash read range");

        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        const auto abi = board_services_abi();
        if (abi != 3 && abi != 4)
            throw std::system_error(EOPNOTSUPP, std::generic_category(), "U230 bit lacks CH2 Flash DMA");
        std::array<unsigned, header_dw> request{{
            (uint32_t(operation) << 24) | abi_magic, make_nonce(), address, length}};
        std::array<unsigned, response_dw> reply{};
        flash_exchange(request, reply, timeout_ms);
        check_flash_response({{reply[0], reply[1], reply[2], reply[3]}}, address, length);
        std::vector<uint8_t> bytes(length);
        for (uint32_t offset = 0; offset < length; ++offset)
            bytes[offset] = uint8_t(reply[header_dw + offset / 4] >> (8 * (offset % 4)));
        return bytes;
    }

    uint32_t read_axi(uint32_t address, control_clock::time_point deadline=control_clock::time_point::max())
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        validate_axi_address(address);
        require_capability(driver::u230::capability_axi, "AXI");
        driver::u230::request req{};
        req.target = driver::u230::target_axi;
        req.opcode = driver::u230::opcode_read32;
        req.address = address;
        const auto result = transact(req,deadline);
        validate_values(result, "AXI");
        return result.values[0];
    }

    void write_axi(uint32_t address, uint32_t value,
                   control_clock::time_point deadline=control_clock::time_point::max())
    {
        std::lock_guard<std::recursive_mutex> guard(_transaction_mutex);
        if (_rf_level_write_addresses || ((_stream_active || _tx_active) && !_stream_internal_write))
            throw U230StateError("AXI write is not permitted in the current RF transaction");
        validate_axi_address(address);
        require_capability(driver::u230::capability_axi, "AXI");
        driver::u230::request req{};
        req.target = driver::u230::target_axi;
        req.opcode = driver::u230::opcode_write32;
        req.address = address;
        req.args[0] = value;
        const auto result = transact(req,deadline);
        validate_values(result, "AXI");
        if (result.values[0] != value) protocol_failure("U230 AXI write echo mismatch");
    }

private:
    driver::u230::response transact(driver::u230::request req,
                                    control_clock::time_point deadline=control_clock::time_point::max())
    {
        std::lock_guard<std::recursive_mutex> transaction_guard(_transaction_mutex);
        if (_poisoned) throw std::runtime_error("U230 control session is closed after a prior transport/protocol error");
        if (_next_seq == UINT32_MAX) throw std::runtime_error("U230 sequence space exhausted; reopen after verified reset");
        const auto remaining_ms=[&]() -> long long {
            if (deadline==control_clock::time_point::max()) return 5000;
            const auto left=deadline-control_clock::now();
            if (left<=control_clock::duration::zero())
                throw std::system_error(ETIMEDOUT,std::generic_category(),"U230 control deadline");
            return std::min<long long>(5000,std::chrono::ceil<std::chrono::milliseconds>(left).count());
        };
        const auto send_timeout=remaining_ms(); // No request issued if the budget is already spent.
        const char* phase = "H2C";
        req.seq = ++_next_seq;
        const auto packet = driver::u230::encode_request(req);
        std::array<uint32_t, 8> tx{};
        std::array<uint32_t, 8> rx{};
        std::memcpy(tx.data(), packet.data(), packet.size());

        driver::u230::response response;
        try {
            errno = 0;
            const int sent = _pcie.block_write(0, tx.data(), 8, send_timeout);
            if (sent < 0) throw_errno("U230 ch0 H2C control request");
            if (sent != 8) throw std::runtime_error("U230 ch0 H2C returned a short DWORD count");

            errno = 0;
            phase = "C2H";
            const int received = _pcie.block_read(0, rx.data(), 8, remaining_ms());
            if (received < 0) throw_errno("U230 ch0 C2H control response");
            if (received != 8) throw std::runtime_error("U230 ch0 C2H returned a short DWORD count");

            response = driver::u230::decode_response(
                reinterpret_cast<const uint8_t*>(rx.data()), packet.size(), req.seq,
                req.target, req.opcode);
        } catch (const driver::u230::protocol_error& error) {
            _poisoned = true;
            std::ostringstream message;
            message << error.what() << std::hex << " requested_seq=0x" << req.seq
                    << " target=0x" << unsigned(req.target) << " opcode=0x" << req.opcode
                    << " address=0x" << req.address << " response_dwords=";
            for (const auto word : rx) message << " 0x" << word;
            throw driver::u230::protocol_error(message.str());
        } catch (const std::exception& error) {
            _poisoned = true;
            std::fprintf(stderr,"U230_CONTROL_FAILURE monotonic_ns=%lld phase=%s seq=%u address=0x%x cause=%s\n",
                trace_ns(),phase,unsigned(req.seq),unsigned(req.address),error.what());
            throw;
        } catch (...) {
            _poisoned = true;
            throw;
        }
        if (response.status != driver::u230::status_ok) {
            std::ostringstream message;
            message << "U230 returned remote status " << response.status << std::hex
                    << " target=0x" << unsigned(req.target) << " opcode=0x" << req.opcode
                    << " address=0x" << req.address << " arg0=0x" << req.args[0];
            throw U230RemoteError(response.status, message.str());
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

    PcieTransport _pcie;
    uint32_t _next_seq = 0;
    bool _poisoned = false;
    bool _iq_fault = false;
    bool _rx_fault = false;
    bool _rx_ring_owned = false;
    struct PendingRxRecovery {
        uint32_t sequence;
        U230RxRecoveryReport report;
    };
    std::optional<PendingRxRecovery> _rx_recovery;
    bool _flash_fault = false;
    unsigned _board_services_abi = 0;
    bool _stream_active = false;
    bool _tx_active = false;
    // Allocate and touch before the first timed START. 4096 submissions
    // cover >100 ms even at 30.72 MS/s 1T with single-packet descriptors.
    driver::u230::TxHistory _tx_history{driver::u230::latency_enabled() ? 4096u : 0u};
    uint32_t _initialized_rate_hz = 0;
    uint32_t _stream_rate_hz = 0, _tx_rate_hz = 0;
    uint32_t _stream_mask = 1, _tx_mask = 1;
    bool _stream_internal_write = false;
    std::optional<uint32_t> _pending_clock_epoch;
    std::optional<uint32_t> _sample_time_epoch;
    std::optional<U230TimeToken> _sample_time_pending;
    std::optional<std::array<uint16_t, 3>> _rf_level_write_addresses;
    bool _rf_tuning = false;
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

U230TxStreamReport U230ControlDevice::transmitTxStream(const U230TxStreamOptions& options, const U230TxPayloadProducer& produce)
{ return _impl->transmit_tx_stream(options,produce); }
U230TxStreamReport U230ControlDevice::transmitTxUntilStopped(const U230TxStreamOptions& options,
        const std::function<bool()>& should_stop,std::chrono::milliseconds timeout,
        const U230TxPayloadProducer& produce)
{ return _impl->transmit_tx_until_stopped(options,should_stop,timeout,produce); }

U230TxStreamReport U230ControlDevice::transmitTxUntilDrained(const U230TxStreamOptions& options,
        std::chrono::milliseconds timeout, const U230TxPacketSource& source)
{ return _impl->transmit_tx_until_stopped(options,{},timeout,{},source); }

U230RxStreamReport U230ControlDevice::receiveRxStream(const U230RxStreamOptions& options, const U230RxPacketConsumer& consume)
{ return _impl->receive_rx_stream(options,consume); }

U230RxStreamReport U230ControlDevice::receiveRxUntilStopped(const U230RxStreamOptions& options,
    const std::function<bool()>& should_stop, std::chrono::milliseconds stop_timeout,
    const U230RxPacketConsumer& consume)
{
    return receiveRxUntilStopped(options, should_stop, stop_timeout, consume, {});
}

U230RxStreamReport U230ControlDevice::receiveRxUntilStopped(const U230RxStreamOptions& options,
    const std::function<bool()>& should_stop, std::chrono::milliseconds stop_timeout,
    const U230RxPacketConsumer& consume, const std::function<void()>& on_armed)
{
    if (!should_stop) throw std::invalid_argument("U230 continuous RX requires a stop predicate");
    std::function<void(U230RxTimebase)> callback;
    if (on_armed) callback = [&on_armed](U230RxTimebase) { on_armed(); };
    // Keep the original callback path free of time snapshot transactions.
    return _impl->receive_rx_stream(options, consume, should_stop, stop_timeout, callback, false);
}

U230RxStreamReport U230ControlDevice::receiveRxUntilStoppedWithTimebase(const U230RxStreamOptions& options,
    const std::function<bool()>& should_stop, std::chrono::milliseconds stop_timeout,
    const U230RxPacketConsumer& consume, const std::function<void(U230RxTimebase)>& on_armed)
{
    if (!should_stop || options.packet_count || !on_armed) throw std::invalid_argument("invalid U230 RX session options");
    return _impl->receive_rx_stream(options, consume, should_stop, stop_timeout, on_armed, true);
}

std::vector<uint8_t> U230ControlDevice::captureRx0(uint32_t samples,uint32_t packet_bytes,uint32_t rate) { return _impl->capture_rx0(samples,packet_bytes,rate); }
#ifndef U230_CONTROL_ONLY_TEST
U230RfConfiguration U230ControlDevice::getRfConfiguration() { return _impl->get_rf_configuration(); }
U230RfConfiguration U230ControlDevice::configureRf(const U230RfConfiguration& value) { return _impl->configure_rf(value); }
U230RfConfiguration U230ControlDevice::tuneRfWithActiveStream(const U230RfConfiguration& value) {
    return _impl->configure_rf(value, true);
}
int32_t U230ControlDevice::setRxGain(size_t channel, int32_t gain_db) { return _impl->set_rx_gain(channel, gain_db); }
uint32_t U230ControlDevice::setTxAttenuation(size_t channel, uint32_t attenuation_mdB) { return _impl->set_tx_attenuation(channel, attenuation_mdB); }
U230RfStreamReport U230ControlDevice::configureRfStream(const U230RfStreamOptions& options) { return _impl->configure_rf_stream(options); }
void U230ControlDevice::enableR1Tx(U230R1Route route) { _impl->enable_r1_tx(route); }
void U230ControlDevice::muteRfTx() { _impl->mute_rf_tx(); }
U230RxStreamReport U230ControlDevice::probePhysical1R1TRx() { return _impl->probe_physical_1r1t(true,true); }
void U230ControlDevice::probePhysical1R1T(bool double_rate) { _impl->probe_physical_1r1t(double_rate); }
U230Ad9361Report U230ControlDevice::initializePhysicalMode(U230PhysicalMode mode, const U230Ad9361Options& options) {
    return _impl->initialize_ad9361(options, false, mode);
}
U230Ad9361Report U230ControlDevice::initializeAd9361(const U230Ad9361Options& options) { return _impl->initialize_ad9361(options); }
#endif
const U230ControlInfo& U230ControlDevice::info() const { return _impl->info(); }
U230RxRecoveryReport U230ControlDevice::recoverRx(std::chrono::milliseconds timeout) { return _impl->recover_rx(timeout); }
void U230ControlDevice::prepareRxRestart() { _impl->prepare_rx_restart(); }
U230StreamCapabilities U230ControlDevice::getStreamCapabilities() { return _impl->stream_capabilities(); }
U230TimeSnapshot U230ControlDevice::getTimeSnapshot() { return _impl->time_operation(1); }
uint32_t U230ControlDevice::getStreamSampleRate() { return _impl->stream_sample_rate(); }
U230TimeSnapshot U230ControlDevice::getTimeSnapshotWithRate(bool& rate_valid) {
    return _impl->get_time_with_rate(rate_valid);
}
uint64_t U230ControlDevice::getTimeNow() { return getTimeSnapshot().tick; }
uint64_t U230ControlDevice::getTimeLastPps() {
    const auto snapshot = getTimeSnapshot();
    if (!snapshot.last_pps_valid) throw std::runtime_error("no PPS observed for selected U230 source");
    return snapshot.last_pps_tick;
}
void U230ControlDevice::setTimeNow(uint64_t tick) { _impl->set_sample_time_now(tick); }
void U230ControlDevice::setTimeNextPps(uint64_t tick) { (void)_impl->time_operation(3,tick); }
void U230ControlDevice::cancelTimeNextPps() { (void)_impl->time_operation(4); }
void U230ControlDevice::setPpsSource(U230PpsSource source) { (void)_impl->time_operation(5,0,source); }
std::vector<U230ClockSource> U230ControlDevice::getClockSources() { return _impl->clock_sources(); }
std::vector<U230PpsSource> U230ControlDevice::getTimeSources() { return _impl->time_sources(); }
U230ClockSource U230ControlDevice::getClockSource() { return getReferenceStatus().clock_source; }
U230PpsSource U230ControlDevice::getTimeSource() { return getTimeSnapshot().source; }
uint32_t U230ControlDevice::setClockSource(U230ClockSource s) { return _impl->clock_source(s); }
void U230ControlDevice::setTimeSource(U230PpsSource s) { setPpsSource(s); }
uint32_t U230ControlDevice::setSyncSource(const U230ReferenceConfig& c,U230PpsSource t) { return _impl->sync_source(c,t); }
U230ReferenceStatus U230ControlDevice::getReferenceStatus() { return _impl->reference_status(); }
U230ReferenceStatus U230ControlDevice::waitReferenceLocked(std::chrono::milliseconds timeout,const std::function<bool()>& cancelled) {
    if(timeout.count()<0)throw std::invalid_argument("negative U230 reference timeout");
    const auto deadline=std::chrono::steady_clock::now()+timeout;
    for(;;) {
        if(cancelled && cancelled())throw std::runtime_error("U230 reference wait cancelled");
        auto s=getReferenceStatus();if(s.control_locked && s.source_present && s.reference_clock_alive && !s.holdover)return s;
        if(std::chrono::steady_clock::now()>=deadline)throw std::runtime_error("U230 reference lock timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
U230TimeToken U230ControlDevice::armTimeNextPps(uint64_t tick) { return _impl->arm_time(tick); }
U230TimeSnapshot U230ControlDevice::waitTimeApplied(const U230TimeToken& token,std::chrono::milliseconds timeout,const std::function<bool()>& cancelled) {
    if(timeout.count()<0)throw std::invalid_argument("negative U230 applied-time timeout");
    const auto deadline=std::chrono::steady_clock::now()+timeout;
    for(;;) {
        if(cancelled && cancelled())throw std::runtime_error("U230 time wait cancelled");
        auto s=getTimeSnapshot();
        if(!s.applied_record_supported)throw std::runtime_error("U230 persistent applied-time capability required");
        if(s.applied_count==token.applied_count) {
            if(s.applied_tick!=token.target_tick || s.applied_epoch!=token.epoch)throw std::runtime_error("U230 time application superseded or mismatched");
            return s;
        }
        if(s.applied_count!=token.applied_count-1u || !s.armed)throw std::runtime_error("U230 time application cancelled or superseded");
        if(std::chrono::steady_clock::now()>=deadline)throw std::runtime_error("U230 time application timeout (PPS may be absent)");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}
U230DmaRingStatus U230ControlDevice::getDmaRingStatus(bool transmit) {
    return _impl->dma_ring_status(transmit);
}
U230DmaRingStatus U230ControlDevice::cancelDmaRing(bool transmit,uint32_t generation,
                                                std::chrono::milliseconds timeout) {
    if(!generation)throw std::invalid_argument("U230 cancellation requires nonzero generation");
    return _impl->dma_ring_status(transmit,generation,timeout);
}
void U230ControlDevice::abortTxAtDacBoundary(std::chrono::milliseconds timeout) {
    _impl->abort_tx_boundary(timeout);
}
uint32_t U230ControlDevice::peek(uint32_t address) { return _impl->peek(address); }
void U230ControlDevice::poke(uint32_t address, uint32_t value) { _impl->poke(address, value); }
uint8_t U230ControlDevice::readSpi8(uint16_t address) { return _impl->read_spi(address); }
void U230ControlDevice::writeSpi8(uint16_t address, uint8_t value) { _impl->write_spi(address, value); }
U230FlashRegion U230ControlDevice::getFlashWriteRegion() { return _impl->flash_write_region(); }
void U230ControlDevice::programFlash(uint32_t address, const std::vector<uint8_t>& image)
{ _impl->program_flash(address, image); }
U230GpsUart U230ControlDevice::readGpsUart(size_t max_bytes, bool clear_errors)
{ return _impl->read_gps_uart(max_bytes, clear_errors); }

std::vector<uint8_t> U230ControlDevice::readFlash(U230FlashRead operation, uint32_t address, uint32_t length)
{
    return _impl->read_flash(operation, address, length);
}

uint32_t U230ControlDevice::readAxi32(uint32_t address) { return _impl->read_axi(address); }
void U230ControlDevice::writeAxi32(uint32_t address, uint32_t value)
{
    if (address == driver::u230::axi_stream_base + 0x3c && value == 9)
        throw U230StateError("use recoverRx() to settle and guard RX DMA before RECOVER_RX");
    if (address == 0x44a200a4)
        throw U230StateError("use initializePhysicalMode for the physical format register");
    _impl->write_axi(address, value);
}

}} // namespace sdr::api
