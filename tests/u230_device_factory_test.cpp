#include "sdr/api/Device.hpp"
#include "sdr/api/DeviceCapabilities.hpp"
#include "src/driver/U230/u230_control_protocol.hpp"
#if IQTAXI_TEST_U230_ENABLED
#include <ant_pcie.h>
#include "src/driver/U230/u230_discovery.hpp"
#include "src/driver/U230/u230_device_impl.hpp"
#endif

#include <array>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <limits>
#include <system_error>
#include <vector>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace {
void check(bool condition, const char* message)
{
    if (!condition) throw std::runtime_error(message);
}
#if IQTAXI_TEST_U230_ENABLED
namespace protocol = sdr::driver::u230;
struct Boundary {
    unsigned opens = 0, closes = 0, requests = 0;
    int selected_id = -1;
    std::array<uint8_t, 32> request{};
    int open_errno = 0, h2c_errno = 0, c2h_errno = 0;
    int sent = 8, received = 8;
    uint32_t product = protocol::product_u230, caps = 0xf;
    uint8_t version = protocol::protocol_version;
    uint16_t status = 0;
    bool bad_nonce = false, bad_seq = false;
    void reset() { *this = Boundary{}; }
} boundary;
#endif
}

#if IQTAXI_TEST_U230_ENABLED
// Interpose only the external library boundary. Factory, protocol validation,
// U230ControlDevice and OS exclusive lease are the production implementations.
struct fpga_t { int id; };
extern "C" fpga_t* fpga_open(int id)
{
    ++boundary.opens;
    boundary.selected_id = id;
    if (boundary.open_errno) { errno = boundary.open_errno; return nullptr; }
    return new fpga_t{id};
}
extern "C" void fpga_close(fpga_t* fpga)
{
    ++boundary.closes;
    delete fpga;
}
extern "C" int fpga_bl_h2c_ch(fpga_t*, unsigned channel, unsigned* words,
                              unsigned length, long long)
{
    check(channel == 0 && length == 8, "factory used IQ or non-control DMA");
    std::memcpy(boundary.request.data(), words, 32);
    ++boundary.requests;
    if (boundary.h2c_errno) { errno = boundary.h2c_errno; return -1; }
    return boundary.sent;
}
extern "C" int fpga_bl_c2h_ch(fpga_t*, unsigned channel, unsigned* words,
                              unsigned length, long long)
{
    check(channel == 0 && length == 8, "factory used IQ or non-control DMA");
    check(boundary.request[5] == protocol::target_sys &&
          protocol::get_u16(boundary.request.data(), 6) == protocol::opcode_get_info,
          "factory sent a configuration command during discovery/open");
    std::array<uint8_t, 32> reply{};
    std::memcpy(reply.data(), "U23R", 4);
    if (boundary.c2h_errno) { errno = boundary.c2h_errno; return -1; }
    reply[4] = boundary.version;
    reply[5] = protocol::target_sys;
    protocol::put_u16(reply, 6, boundary.status);
    protocol::put_u32(reply, 8, protocol::get_u32(boundary.request.data(), 8) + boundary.bad_seq);
    protocol::put_u16(reply, 12, protocol::opcode_get_info);
    protocol::put_u32(reply, 16, boundary.product);
    protocol::put_u32(reply, 20, 0x2052201e);
    protocol::put_u32(reply, 24, boundary.caps);
    protocol::put_u32(reply, 28, protocol::get_u32(boundary.request.data(), 16) ^ boundary.bad_nonce);
    std::memcpy(words, reply.data(), 32);
    return boundary.received;
}
#endif

class LegacyDevice final : public sdr::api::Device {
public:
    std::string get_device_name() override {return "legacy-test";}
    const sdr::api::DeviceProfile& get_profile() const override {return sdr::api::e200_udp_profile();}
    sdr::api::rx_streamer::sptr get_rx_stream() override {return {};}
    sdr::api::tx_streamer::sptr get_tx_stream() override {return {};}
    uint64_t getTimeTicks() override {return 0;}
    void setTimestamp(uint64_t,uint32_t) override {}
    void set_channel_enable(uint32_t) override {}
    uint32_t getSampleRate() override {return 0;}
    void setSampleRate(double) override {}
    void set_rx_freq(uint64_t,size_t) override {}
    void set_tx_freq(uint64_t,size_t) override {}
    uint64_t get_rx_freq(size_t) override {return 0;}
    uint64_t get_tx_freq(size_t) override {return 0;}
    uint32_t get_rx_gain(size_t) override {return 0;}
    uint32_t get_tx_atten(size_t) override {return 0;}
    void set_rx_gain(uint32_t,size_t) override {}
    void set_tx_atten(uint32_t,size_t) override {}
    void set_dma_mode(uint32_t) override {}
};
int main()
{
    try {
        LegacyDevice legacy;
        check(sdr::api::queryU230Capabilities(legacy)==nullptr,"old Device falsely advertises U230 capabilities");
#if IQTAXI_TEST_U230_ENABLED
        namespace u230 = sdr::driver::u230;
        const int id = 100000 + static_cast<int>(::getpid());
        const std::string addr = std::to_string(id);
        auto expect_error = [](auto&& fn, const char* text) {
            try { fn(); }
            catch (const std::exception& error) {
                check(std::string(error.what()).find(text) != std::string::npos,
                      "wrong diagnostic for unsupported/invalid operation");
                return;
            }
            throw std::runtime_error("expected operation to fail explicitly");
        };
        check(u230::parse_fpga_id("") == 0 && u230::parse_fpga_id("0") == 0 &&
              u230::normalize_address("0007") == "7", "address canonicalization failed");
        check(u230::parse_fpga_id(std::to_string(std::numeric_limits<int>::max())) ==
              std::numeric_limits<int>::max(), "largest syntactically valid ID rejected");
        for (const std::string& bad : std::vector<std::string>{"-1", "+0", " 0", "0 ", "1x", "0x0", "/dev/ant_pcie",
                                      "2147483648", "99999999999999999999999999999",
                                      std::string("0\0x", 3), std::string("\xff", 1)}) {
            const auto opens = boundary.opens;
            expect_error([&] { (void)u230::parse_fpga_id(bad); }, "FPGA ID");
            expect_error([&] { (void)sdr::api::Device::makeDevice("U230", bad); }, "FPGA ID");
            check(boundary.opens == opens, "invalid address opened the transport");
        }
        check(u230::is_device_name("U230") && u230::is_device_name("U230_PCIE"), "alias lost");
        for (const char* other : {"E100", "E200", "E206", "M300", "M300_XDMA", "FNIC_XDMA",
                                  "U230_UDP", "", "u230"})
            check(!u230::is_device_name(other), "non-U230 name was routed to U230");
        check(!sdr::api::Device::makeDevice("not-a-device", addr), "unknown factory changed");
        for (const char* alias : {"U230", "U230_PCIE"}) {
            boundary.reset();
            {
                auto device = sdr::api::Device::makeDevice(alias, "000" + addr);
                check(bool(device), "U230 is missing from Device::makeDevice");
                check(device->get_device_name() == "U230", "incorrect product identity");
                check(sdr::api::queryU230Capabilities(*device) != nullptr, "U230 optional capability interface missing");
                const auto& profile = device->get_profile();
                check(profile.product == "U230" && profile.transport == "pcie" &&
                      profile.rf_frontend == "AD9361", "incorrect U230 profile");
                check(profile.rx_frequency_hz.minimum == 70e6 && profile.tx_frequency_hz.minimum == 47e6,
                      "incorrect nominal RF envelope");
                auto* impl = dynamic_cast<sdr::driver::u230_device_impl*>(device.get());
                check(impl && impl->fpga_id() == id && impl->address() == addr &&
                      impl->control_info().build_id == 0x2052201e &&
                      impl->control_info().capabilities == 0xf, "identified control metadata lost");
                check(boundary.opens == 1 && boundary.requests == 1 &&
                      boundary.selected_id == id, "factory opened/probed more than once");
                expect_error([&] { device->setTimestamp(10, 2); }, "timestamp mode");
                expect_error([&] { device->set_channel_enable(3); }, "not supported");
                expect_error([&] { (void)device->getSampleRate(); }, "initialize AD9361");
                expect_error([&] { device->setSampleRate(61440000); }, "initialize AD9361");
                expect_error([&] { device->set_rx_freq(2400000000, 0); }, "initialize AD9361");
                expect_error([&] { device->set_tx_freq(2400000000, 1); }, "initialize AD9361");
                expect_error([&] { (void)device->get_rx_freq(0); }, "initialize AD9361");
                expect_error([&] { (void)device->get_tx_freq(1); }, "initialize AD9361");
                expect_error([&] { (void)device->get_rx_gain(0); }, "initialize AD9361");
                expect_error([&] { (void)device->get_tx_atten(1); }, "initialize AD9361");
                expect_error([&] { device->set_rx_gain(10, 0); }, "initialize AD9361");
                expect_error([&] { device->set_tx_atten(60, 1); }, "initialize AD9361");
                expect_error([&] { device->set_dma_mode(0); }, "not supported");
                expect_error([&] { device->set_clock_reference_source(sdr::api::ClockReferenceSource::pps); },
                             "does not support");
                check(boundary.requests == 1, "unsupported call touched hardware");
                // Stream capability probing is exercised in u230_device_capabilities_test.
                const auto busy = u230::probe(addr);
                check(busy.status == u230::probe_status::busy && !busy.error.empty(),
                      "discovery failed to distinguish an exclusively owned device");
                expect_error([&] { (void)sdr::api::Device::makeDevice("U230_PCIE", addr); }, "busy");
                check(boundary.opens == 1, "second open bypassed the exclusive lease");
            }
            check(boundary.opens == boundary.closes, "factory leaked its control handle");
            auto result = u230::probe("000" + addr);
            check(result.status == u230::probe_status::available && result.error.empty() &&
                  result.info.addr == addr && result.info.fpga_id == id &&
                  result.info.build_id == 0x2052201e && result.info.capabilities == 0xf,
                  "discovery did not return verified, canonical identity");
            check(boundary.opens == 2 && boundary.closes == 2 && boundary.requests == 2,
                  "discovery configured RF, retried or leaked the exclusive lease");
        }
        for (unsigned fault = 0; fault < 7; ++fault) {
            boundary.reset();
            switch (fault) {
            case 0: boundary.product ^= 1; break;
            case 1: boundary.bad_nonce = true; break;
            case 2: boundary.caps = 1; break;
            case 3: boundary.version = 2; break;
            case 4: boundary.bad_seq = true; break;
            case 5: boundary.status = protocol::status_unsupported; break;
            case 6: boundary.caps = 2; break;
            }
            const auto result = u230::probe(addr);
            check(result.status == u230::probe_status::incompatible && !result.error.empty() &&
                  result.info.fpga_id == -1, "discovery accepted incompatible identity/ABI");
            check(boundary.opens == 1 && boundary.closes == 1 && boundary.requests == 1,
                  "bad identity was retried or leaked a handle");
            bool factory_rejected = false;
            try { (void)sdr::api::Device::makeDevice("U230", addr); }
            catch (const std::runtime_error&) { factory_rejected = true; }
            check(factory_rejected && boundary.opens == 2 && boundary.closes == 2,
                  "factory returned a partially initialized incompatible device");
            boundary.reset();
            auto reopened = sdr::api::Device::makeDevice("U230", addr);
            check(bool(reopened), "failed identify did not release the lease");
        }
        for (const int code : {EACCES, EPERM, ENOENT, ENODEV, ENXIO, EINVAL, EIO}) {
            boundary.reset(); boundary.open_errno = code;
            const auto result = u230::probe(addr);
            const auto expected = (code == EACCES || code == EPERM) ? u230::probe_status::permission_denied :
                ((code == ENOENT || code == ENODEV || code == ENXIO) ? u230::probe_status::not_found :
                 (code == EINVAL ? u230::probe_status::invalid_address : u230::probe_status::transport_error));
            check(result.status == expected && !result.error.empty() && result.info.fpga_id == -1,
                  "transport/open failure misclassified or stale discovery info retained");
            check(boundary.requests == 0 && boundary.closes == 0, "failed open issued DMA or closed null");
        }
        for (unsigned fault = 0; fault < 4; ++fault) {
            boundary.reset();
            if (fault == 0) boundary.h2c_errno = ETIMEDOUT;
            if (fault == 1) boundary.c2h_errno = EIO;
            if (fault == 2) boundary.sent = 7;
            if (fault == 3) boundary.received = 7;
            const auto result = u230::probe(addr);
            check(result.status == u230::probe_status::transport_error && !result.error.empty(),
                  "DMA timeout/short transfer was reported as not found or compatible");
            check(boundary.requests == 1 && boundary.closes == 1, "failed probe retried or leaked");
        }
        // The same errno means something different after opening the device:
        // an endpoint disappearing during DMA must not become "not found".
        for (const int code : {ENODEV, ENXIO, ENOENT, EACCES, EAGAIN, EINVAL}) {
            boundary.reset(); boundary.h2c_errno = code;
            const auto result = u230::probe(addr);
            check(result.status == u230::probe_status::transport_error,
                  "DMA failure was misreported as an open/discovery failure");
        }
        boundary.reset(); boundary.caps = 3;
        auto control_only = u230::probe(addr);
        check(control_only.status == u230::probe_status::available && control_only.info.capabilities == 3,
              "control-only image was confused with a false RF capability");
        boundary.reset();
        auto invalid = u230::probe("-1");
        check(invalid.status == u230::probe_status::invalid_address && boundary.opens == 0,
              "invalid probe address touched hardware");

#else
        for (const char* alias : {"U230", "U230_PCIE"}) {
            bool rejected = false;
            try { (void)sdr::api::Device::makeDevice(alias, "0"); }
            catch (const std::runtime_error& error) {
                rejected = std::string(error.what()).find("not enabled") != std::string::npos;
            }
            check(rejected, "disabled U230 factory did not report not enabled");
        }
#endif
        std::cout << "PASS_U230_DEVICE_FACTORY\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL_U230_DEVICE_FACTORY " << error.what() << '\n';
        return 1;
    }
}

#ifdef V3PCIE_CANCEL_CAPABILITY
extern "C" int fpga_ring_cancel_query(fpga_t*, unsigned, fpga_ring_cancel_req*) {
    errno=ENOTTY;return -1; // This boundary deliberately models the old driver.
}
extern "C" int fpga_ring_cancel_all(fpga_t*, unsigned, unsigned, unsigned, fpga_ring_cancel_req*) {
    errno=ENOTTY;return -1;
}
#endif
