#include "sdr/api/U230ControlDevice.hpp"
#include <ant_pcie.h>
#include "../src/driver/U230/u230_iq_protocol.hpp"
#include "../src/driver/U230/u230_gps_rmc.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <thread>
#include <vector>
#include <unistd.h>

// Only the external ant_pcie boundary is faked. The real implementation TU is linked.
struct fpga_t { int id; };
namespace {
using Device = sdr::api::U230ControlDevice;
using Packet = std::array<uint8_t, 32>;
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
template<class Error = std::exception, class Fn>
void throws(Fn fn, const char* message)
{
    try { fn(); } catch (const Error&) { return; }
    throw std::runtime_error(message);
}
uint32_t word(const Packet& p, unsigned offset)
{
    return uint32_t(p[offset]) | (uint32_t(p[offset+1]) << 8) |
           (uint32_t(p[offset+2]) << 16) | (uint32_t(p[offset+3]) << 24);
}
void put(Packet& p, unsigned offset, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) p[offset+i] = uint8_t(value >> (8*i));
}
struct Boundary {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<Packet> requests;
    std::deque<Packet> pending;
    std::map<uint64_t, uint32_t> registers;
    std::function<void(Packet&)> alter;
    std::function<void(unsigned)> before_iq;
    uint32_t caps = 0xf;
    int h2c_result = 8, c2h_result = 8;
    bool h2c_throw = false, c2h_throw = false, overlap_probe = false;
    unsigned c2h_calls = 0, closes = 0, opens = 0, in_flight = 0, max_in_flight = 0;
    int selected_id = -1;
    std::array<unsigned, 4> flash_request{};
    unsigned flash_h2c = 0;
    unsigned flash_c2h = 0;
    unsigned flash_status = 0;
    bool flash_bad_seq = false;
    bool flash_program_profile = false, flash_fail_verify = false;
    std::array<uint8_t, 8192> flash_data{};
    unsigned flash_erases = 0, flash_programs = 0;
    std::array<uint8_t,131072> mapped{},tx_mapped{};unsigned iq_calls=0;bool iq_timeout=false;
    unsigned stream_packets=0,tx_packets=0;bool tx_fault=false,tx_queue_available=false;
    std::vector<std::vector<uint8_t>> tx_memory;
    std::deque<std::pair<unsigned,unsigned>> tx_pending;
    bool tx_cancel_enabled=false,tx_cancel_settled=false;
    unsigned tx_cancel_timeouts=0,tx_generation=41;
    int tx_setup_error=0;
    std::function<void(fpga_rx_ring_req&)> tx_cancel_terminal;
    std::vector<unsigned> tx_cleanup_trace;
    uint64_t tx_first=0;
    std::vector<std::vector<uint8_t>> ring_memory;
    std::deque<std::pair<unsigned,unsigned>> ring_pending;
    bool check_close_lease=false, close_kept_lease=false;
    int recover_guard_error=0;
    bool recover_guarded=false;
    unsigned rx_cancel_timeouts=0, rx_cancel_calls=0;
    void reset(uint32_t capabilities = 0xf)
    {
        check_close_lease=close_kept_lease=false;
        recover_guard_error=0; recover_guarded=false;
        rx_cancel_timeouts=rx_cancel_calls=0;
        tx_cancel_enabled=tx_cancel_settled=false;
        tx_cancel_timeouts=0;
        tx_setup_error=0;
        tx_generation=41;
        tx_cancel_terminal={};
        tx_cleanup_trace.clear();
        tx_queue_available=false;tx_memory.clear();tx_pending.clear();tx_fault=false;iq_calls=0;iq_timeout=false;tx_packets=0;tx_first=0;ring_memory.clear();ring_pending.clear();
        flash_request = {}; flash_h2c = flash_c2h = flash_status = 0; flash_bad_seq = false;
        flash_program_profile = flash_fail_verify = false;
        flash_erases = flash_programs = 0;
        flash_data.fill(0xff);
        requests.clear(); pending.clear(); registers.clear(); alter = {}; before_iq={}; caps = capabilities;
        h2c_result = c2h_result = 8; h2c_throw = c2h_throw = overlap_probe = false;
        c2h_calls = closes = opens = in_flight = max_in_flight = 0; selected_id = -1;
    }
} boundary;
const int test_id = 100000 + int(::getpid()); // Per-process advisory lock, no physical board.
uint64_t key(uint8_t target, uint32_t address) { return (uint64_t(target) << 32) | address; }
void check_request(uint8_t target, uint16_t opcode, uint32_t address, uint32_t value = 0)
{
    const auto& actual = boundary.requests.back();
    check(actual[5] == target && (uint16_t(actual[6]) | uint16_t(actual[7] << 8)) == opcode && word(actual, 12) == address &&
          word(actual, 16) == value && word(actual, 20) == 0 && word(actual, 24) == 0 && word(actual, 28) == 0,
          "target/opcode/address/payload routing mismatch");
}
void expect_closed(Device& device)
{
    const auto before = boundary.requests.size();
    const auto reads = boundary.c2h_calls;
    throws([&] { device.peek(0); }, "poisoned session accepted a request");
    check(boundary.requests.size() == before && boundary.c2h_calls == reads,
          "poisoned session issued DMA");
}
void test_flash_dma_channel()
{
    using Read = sdr::api::U230FlashRead;
    boundary.reset();
    Device device(test_id);
    throws<std::system_error>([&] { device.readFlash(Read::Jedec, 0, 3); }, "old bit enabled CH2");
    check(boundary.flash_h2c == 0, "old bit received Flash DMA");
    boundary.registers[key(0x20, 0x44a20400)] = 3;
    const auto bytes = device.readFlash(Read::Address32, 0x1000000, 19);
    check(bytes.size() == 19 && bytes.at(0) == 0xa1 && bytes.at(1) == 0xb2 &&
          bytes.at(2) == 0xc3 && bytes.at(18) == 0xc3, "CH2 Flash byte order or tail");
    check(boundary.flash_request[0] == 0x04014655 && boundary.flash_request[1] != 0 &&
          boundary.flash_request[2] == 0x1000000 && boundary.flash_request[3] == 19,
          "CH2 Flash request layout");
    throws<std::invalid_argument>([&] { device.readFlash(Read::Address24, 0xffffff, 2); },
                                  "out-of-range read accepted");
    check(boundary.flash_h2c == 1 && boundary.flash_c2h == 1, "invalid address issued CH2 DMA");
    boundary.flash_status = 3;
    throws([&] { device.readFlash(Read::Jedec, 0, 3); }, "not-ready status accepted");
    boundary.flash_status = 0;
    check(device.readFlash(Read::Jedec, 0, 3).size() == 3, "remote rejection blocked a later read");
    boundary.flash_bad_seq = true;
    throws([&] { device.readFlash(Read::Jedec, 0, 3); }, "mismatched reply accepted");
    const auto submitted = boundary.flash_h2c;
    throws([&] { device.readFlash(Read::Jedec, 0, 3); }, "uncertain CH2 transfer was reused");
    check(boundary.flash_h2c == submitted, "uncertain CH2 session submitted DMA");
    check(device.peek(0) == 0x30333255, "CH2 error affected CH0");
}
void test_flash_update_and_gps()
{
    boundary.reset();
    boundary.registers[key(0x20, 0x44a20400)] = 4;
    boundary.registers[key(0x20, 0x44a20404)] = 2;
    boundary.registers[key(0x20, 0x44a20408)] = 0x124;
    boundary.registers[key(0x20, 0x44a2040c)] = 3;
    Device device(test_id);
    const auto gps = device.readGpsUart(2);
    check(gps.bytes == std::vector<uint8_t>{'$','$'} && gps.overflow && !gps.framing_error &&
          gps.pins == 3, "GPS UART bytes or status mismatch");
    const std::string rmc = "$GPRMC,123519,A,4807.038,N,01131.000,E,022.4,084.4,230394,003.1,W*6A";
    check(sdr::driver::u230::valid_rmc(rmc) && !sdr::driver::u230::valid_rmc(rmc + "0") &&
          !sdr::driver::u230::valid_rmc(rmc.substr(0, rmc.size() - 1) + "B"), "GPS RMC checksum validation");
    boundary.flash_program_profile = true;
    const auto region = device.getFlashWriteRegion();
    check(region.start == 0x1001000 && region.limit == 0x1003000, "write region wire layout");
    throws<std::invalid_argument>([&] { device.programFlash(0x1002000, std::vector<uint8_t>(4097)); },
                                 "old data outside write region could be erased");
    check(boundary.flash_erases == 0 && boundary.flash_programs == 0, "range check triggered mutation");
    std::vector<uint8_t> image(257);
    boundary.registers[key(0x20, 0x44a20000)] = 2;
    boundary.registers[key(0x20, 0x44a20008)] = 0x11;
    throws<sdr::api::U230StateError>([&] { device.programFlash(region.start, image); },
                                  "unsettled RX stream allowed Flash mutation");
    // The same RF idle guard runs before configuring the radio. A previous
    // process may have left a sticky RX fault with no live receive thread.
    auto rx = [](unsigned off) -> uint32_t& { return boundary.registers[key(0x20, 0x44a20000+off)]; };
    rx(8)=0x888; rx(0xc)=1; rx(0x6c)=123; rx(0x70)=1;
    const auto before_fault=boundary.requests.size();
    try {
        device.programFlash(region.start, image);
        throw std::runtime_error("faulted RX passed idle guard");
    } catch (const sdr::api::U230StateError& e) {
        const std::string reason=e.what();
        check(reason.find("RX FAULT")!=std::string::npos && reason.find("queue full")!=std::string::npos &&
              reason.find("first_error_tick=4294967419")!=std::string::npos, "missing RX fault diagnostic");
    }
    for (auto i=before_fault; i<boundary.requests.size(); ++i)
        check(boundary.requests[i][6]!=2,"RF idle guard tried to clear RX without DMA guard");
    rx(0xc)=0; rx(0x6c)=0; rx(0x70)=0;
    boundary.registers[key(0x20, 0x44a20008)] = 0;
    for (unsigned i = 0; i < image.size(); ++i) image[i] = uint8_t(i ^ 0x34);
    device.programFlash(region.start, image);
    check(boundary.flash_erases == 0 && boundary.flash_programs == 2 &&
          std::equal(image.begin(), image.end(), boundary.flash_data.begin()) &&
          boundary.flash_data[257] == 0xff, "programmed image, byte order or final sector padding mismatch");
    device.programFlash(region.start, image);
    check(boundary.flash_erases == 0 && boundary.flash_programs == 2, "matching image was rewritten");
    const std::vector<uint8_t> blank(4096, 0xff);
    device.programFlash(region.start, blank);
    check(boundary.flash_erases == 1 && boundary.flash_programs == 2 &&
          std::equal(blank.begin(), blank.end(), boundary.flash_data.begin()),
          "restoring an occupied sector to erased state issued page programs or left data");
    boundary.flash_fail_verify = true;
    throws([&] { device.programFlash(region.start + 4096, image); }, "bad readback reported success");
    const auto mutations = boundary.flash_programs;
    throws([&] { device.programFlash(region.start, image); }, "failed verify accepted another mutation");
    check(mutations == boundary.flash_programs && device.peek(0) == 0x30333255,
          "Flash failure escaped CH2");
}
void test_local_and_identity()
{
    boundary.reset();
    {
        Device device(test_id);
        check(boundary.selected_id == test_id, "FPGA selection lost");
        check(device.info().build_id == 0x20261107 && device.info().capabilities == 0xf, "GET_INFO lost");
        check(word(boundary.requests[0], 16) != 0, "missing nonce");
        device.poke(0x10, 0xa55a1234);
        check(device.peek(0x10) == 0xa55a1234, "LOCAL scratch regression");
        check(device.peek(0) == 0x30333255, "LOCAL identity regression");
    }
    check(boundary.closes == 1, "device did not close");
    for (unsigned offset : {16u, 28u}) {
        boundary.reset();
        boundary.alter = [=](Packet& p) { p[offset] ^= 1; };
        throws([&] { Device device(test_id); }, "bad identity/nonce accepted");
        check(boundary.closes == 1, "failed identify leaked handle");
        boundary.alter = {};
        Device reopened(test_id); // Failed constructor must release the advisory lock.
    }
}
void test_lease_during_driver_close()
{
    for (const bool identify_fails : {false, true}) {
        boundary.reset();
        boundary.check_close_lease = true;
        if (identify_fails) {
            boundary.alter = [](Packet& p) { p[16] ^= 1; };
            throws([&] { Device device(test_id); }, "bad identity accepted");
        } else {
            Device device(test_id);
            throws<sdr::api::U230AccessError>([&] { Device other(test_id); },
                                            "simultaneous session acquired lease");
        }
        check(boundary.opens == 1 && boundary.closes == 1, "driver open/close count mismatch");
        check(boundary.close_kept_lease, "U230 lease released before ant_pcie close");
        boundary.alter = {};
        Device reopened(test_id);
        check(boundary.opens == 2, "U230 lease not released after driver close");
    }
}
void test_remote_status_keeps_local()
{
    for (uint8_t status : {4, 8, 9, 10, 11, 12}) {
        boundary.reset();
        Device device(test_id);
        boundary.alter = [=](Packet& p) { p[6] = status; put(p, 16, 0); };
        const auto before = boundary.requests.size();
        throws([&] { device.poke(0x10, 0x12345678); }, "remote status accepted");
        check(boundary.requests.size() == before + 1, "write automatically retried");
        boundary.alter = {};
        check(device.peek(0) == 0x30333255, "remote error poisoned LOCAL");
    }
}
void test_peripheral_routing_and_validation()
{
    boundary.reset(); Device device(test_id);
    for (uint16_t address : {uint16_t(0), uint16_t(0x37), uint16_t(0x3ff)}) {
        boundary.registers[key(0x21, address)] = 0xa7;
        check(device.readSpi8(address) == 0xa7, "SPI read result mismatch"); check_request(0x21, 3, address);
        device.writeSpi8(address, 0xff); check_request(0x21, 2, address, 0xff);
        device.writeSpi8(address, 0); check_request(0x21, 2, address, 0);
    }
    for (uint32_t address : {0x44a00000u, 0x44a0fffcu, 0x44a10000u, 0x44a1fffcu, 0x44a20000u, 0x44a2fffcu}) {
        boundary.registers[key(0x20, address)] = 0xfedcba98;
        check(device.readAxi32(address) == 0xfedcba98, "AXI read result mismatch"); check_request(0x20, 3, address);
        device.writeAxi32(address, 0x87654321); check_request(0x20, 2, address, 0x87654321);
        device.writeAxi32(address, 0); check_request(0x20, 2, address, 0);
    }
    const auto before = boundary.requests.size(); const auto reads = boundary.c2h_calls;
    for (uint16_t address : {uint16_t(0x400), uint16_t(0xffff)}) {
        throws<std::invalid_argument>([&] { device.readSpi8(address); }, "bad SPI address accepted");
        throws<std::invalid_argument>([&] { device.writeSpi8(address, 0); }, "bad SPI write address accepted");
    }
    for (uint32_t address : {0u, 0x44a00001u, 0x44a0ffffu, 0x44a30000u, 0xffffffffu}) {
        throws<std::invalid_argument>([&] { device.readAxi32(address); }, "bad AXI address accepted");
        throws<std::invalid_argument>([&] { device.writeAxi32(address, 0); }, "bad AXI write address accepted");
    }
    check(before == boundary.requests.size() && reads == boundary.c2h_calls, "invalid address issued DMA");
}
void test_capability_missing_before_dma()
{
    for (uint32_t caps : {3u, 7u, 11u}) {
        boundary.reset(caps); Device device(test_id);
        const auto before = boundary.requests.size();
        if (!(caps & 4)) throws([&] { device.readSpi8(0x37); }, "SPI capability not enforced");
        if (!(caps & 8)) throws([&] { device.readAxi32(0x44a10000); }, "AXI capability not enforced");
        check(before == boundary.requests.size(), "missing capability issued DMA");
        device.poke(0x10, 0xa55a); check(device.peek(0x10) == 0xa55a, "P1 LOCAL API regressed");
    }
}
void test_peripheral_status_and_echo()
{
    for (uint8_t status : {4, 5, 6, 7, 8, 9, 10, 11, 12}) {
        boundary.reset(); Device device(test_id);
        boundary.alter = [=](Packet& p) { p[6] = status; put(p, 16, 0); };
        const auto before = boundary.requests.size();
        try {
            device.writeAxi32(0x44a10008, 0x12345678);
            throw std::runtime_error("remote status not classified");
        } catch (const sdr::api::U230RemoteError& error) {
            check(error.status() == status, "remote status number was lost");
            const std::string message = error.what();
            check(message.find("address=0x44a10008 arg0=0x12345678") != std::string::npos,
                  "remote error did not identify the rejected AXI write");
        }
        check(boundary.requests.size() == before + 1, "remote write was retried");
        boundary.alter = {};
        check(device.peek(0) == 0x30333255, "remote error poisoned LOCAL");
    }
    for (unsigned target = 0; target < 2; ++target) {
        boundary.reset(); Device device(test_id);
        boundary.alter = [](Packet& p) { p[16] ^= 1; };
        throws([&] {
            if (target == 0) device.writeSpi8(0x37, 0xa5);
            else device.writeAxi32(0x44a10008, 0x12345678);
        }, "write echo mismatch accepted");
        expect_closed(device);
    }
}
void test_corrupt_identity_closes()
{
    for (unsigned offset : {0u, 4u, 5u, 8u, 12u, 14u}) {
        boundary.reset();
        Device device(test_id);
        boundary.alter = [=](Packet& p) { p[offset] ^= 1; };
        throws([&] { device.peek(0); }, "corrupt response accepted");
        expect_closed(device);
    }
}
void test_transport_closes()
{
    for (bool send : {true, false}) {
        for (int result : {-1, 0, 7, 9, 100}) {
            boundary.reset();
            Device device(test_id);
            (send ? boundary.h2c_result : boundary.c2h_result) = result;
            const auto reads = boundary.c2h_calls;
            throws([&] { device.poke(0x10, 0xabcd); }, "bad DMA count accepted");
            check(boundary.requests.size() == 2, "transport write retried");
            if (send) check(boundary.c2h_calls == reads, "C2H after failed H2C");
            expect_closed(device);
        }
        boundary.reset();
        Device device(test_id);
        (send ? boundary.h2c_throw : boundary.c2h_throw) = true;
        throws([&] { device.peek(0); }, "boundary exception swallowed");
        expect_closed(device);
    }
}
void prepare_capture(bool complete=true)
{
    auto& r=boundary.registers;
    r[key(0x20,0x44a20000)]=1;r[key(0x20,0x44a20004)]=0x103;
    boundary.alter=[complete](Packet&) {
        const auto& req=boundary.requests.back();
        if(req[5]==0x20 && req[6]==2 && word(req,12)==0x44a2003c) {
            auto& regs=boundary.registers;auto& seq=regs[key(0x20,0x44a20040)];++seq;
            if(complete)regs[key(0x20,0x44a20044)]=seq;
            const auto op=word(req,16);
            regs[key(0x20,0x44a20008)]=op==1 ? 0x30 : 0;
            regs[key(0x20,0x44a20078)]=regs[key(0x20,0x44a20020)];
        }
    };
}
void test_bounded_capture()
{
    boundary.reset();Device d(test_id);prepare_capture();
    const auto before=boundary.requests.size();
    throws<std::invalid_argument>([&]{d.captureRx0(3);},"misaligned finite count accepted");
    throws<std::invalid_argument>([&]{d.captureRx0(16388);},"buffer overrun accepted");
    throws<std::invalid_argument>([&]{d.captureRx0(16,4097);},"bad packet accepted");
    check(boundary.requests.size()==before,"invalid capture touched hardware");
    const auto data=d.captureRx0(12,48);
    check(data.size()==80 && boundary.iq_calls==1,"bounded DMA length");
    const auto first=sdr::driver::u230::decode_iq_header(data.data(),data.size(),false);
    const auto last=sdr::driver::u230::decode_iq_header(data.data()+48,data.size()-48,false);
    check(first.length==48 && last.length==32 && last.seq==1 && last.timestamp==first.timestamp+8,"short final packet copy");
    d.captureRx0(16,48);check(boundary.iq_calls==2,"next capture");
}
void test_capture_timeout_ownership()
{
    boundary.reset();Device d(test_id);prepare_capture();boundary.iq_timeout=true;
    throws([&]{d.captureRx0(12,48);},"DMA timeout accepted");
    check(boundary.iq_calls==1,"DMA retried");
    const auto before=boundary.requests.size();
    throws([&]{d.captureRx0(12,48);},"timed-out DMA slot reused");
    check(boundary.requests.size()==before,"faulted session reset/flushed hardware");
    d.peek(0); // ch0 diagnostics remain usable after uncertain ch1 ownership.
}
void test_radio_timeout_ownership()
{
    boundary.reset();Device d(test_id);prepare_capture(false);
    throws([&]{d.captureRx0(12,48);},"radio mailbox timeout accepted");
    check(boundary.iq_calls==0,"DMA submitted before capture acknowledgement");
    const auto before=boundary.requests.size();
    throws([&]{d.captureRx0(12,48);},"pending mailbox reused");
    check(boundary.requests.size()==before,"late ACK could alias a new command");
}
void prepare_stream()
{
    auto& regs=boundary.registers;
    regs[key(0x20,0x44a20000)]=2;
    regs[key(0x20,0x44a20004)]=0x603;
    boundary.alter=[](Packet&) {
        const auto& req=boundary.requests.back();
        if(req[5]==0x20 && req[6]==2 && word(req,12)==0x44a2003c) {
            auto& r=boundary.registers;
            ++r[key(0x20,0x44a20040)];r[key(0x20,0x44a20044)]=r[key(0x20,0x44a20040)];
            const auto op=word(req,16);
            if(op==1){r[key(0x20,0x44a20008)]=0x822;boundary.stream_packets=0;}
            else if(op==7)r[key(0x20,0x44a20008)]=0x800;
            else if(op==6){r[key(0x20,0x44a20078)]=boundary.stream_packets;r[key(0x20,0x44a20068)]=3;}
        }
    };
}
void test_continuous_stream()
{
    boundary.reset();Device d(test_id);prepare_stream();
    sdr::api::U230RxStreamOptions options;options.packet_count=100;options.packets_per_dma=16;
    unsigned callbacks=0;
    const auto report=d.receiveRxStream(options,[&](const uint8_t*,size_t bytes){check(bytes%4096==0,"stream callback length");++callbacks;});
    check(report.packets==100 && report.dma_count==7 && callbacks==7,"continuous stream DMA aggregation");
    check(report.samples_per_channel==102000 && report.fpga_queue_high_water==3,"continuous report");
    check(boundary.registers[key(0x20,0x44a20008)]==0x800,"completed stream not flushed");
    options.channel_mask=3;
    const auto dual=d.receiveRxStream(options);
    check(dual.samples_per_channel==51000 && dual.last_tick==dual.first_tick+50999,"dual sample clock");
}
void test_rx_only_legacy_capabilities()
{
    boundary.reset();Device d(test_id);prepare_stream();
    auto original=boundary.alter;
    boundary.alter=[&](Packet& response) {
        original(response);
        const auto& req=boundary.requests.back();
        if(req[5]==0x20 && (word(req,12)&0xffffff00)==0x44a20100)response[6]=5; // BAD_ADDRESS
    };
    sdr::api::U230RxStreamOptions options;options.packet_count=2;options.packets_per_dma=1;
    for(auto mask: {1u,3u}) {
        options.channel_mask=mask;
        const auto report=d.receiveRxStream(options);
        check(report.samples_per_channel==(mask==3?1020:2040),"RX-only legacy mask rejected");
    }
    const auto calls=boundary.iq_calls;
    options.channel_mask=2;
    throws<std::invalid_argument>([&]{d.receiveRxStream(options);},"RX-only image accepted mask2");
    check(boundary.iq_calls==calls,"unsupported RX2 mode submitted DMA");
    options.channel_mask=1;
    d.receiveRxStream(options); // Unsupported mode must not poison valid legacy use.
    boundary.alter=[&](Packet& response) {
        original(response);
        const auto& req=boundary.requests.back();
        if(req[5]==0x20 && word(req,12)==0x44a20104)response[6]=8; // TIMEOUT is not absence.
    };
    throws<sdr::api::U230RemoteError>([&]{d.receiveRxStream(options);},"capability timeout hidden as legacy absence");
}

void test_stream_dma_fault_ownership()
{
    boundary.reset();Device d(test_id);prepare_stream();boundary.iq_timeout=true;
    sdr::api::U230RxStreamOptions options;options.packet_count=100;options.packets_per_dma=16;
    throws([&]{d.receiveRxStream(options);},"continuous DMA failure accepted");
    const auto calls=boundary.iq_calls;const auto requests=boundary.requests.size();
    throws([&]{d.receiveRxStream(options);},"faulted continuous mapping reused");
    sdr::api::U230TxStreamOptions peer;
    throws([&]{d.transmitTxStream(peer,[](uint8_t*,size_t,uint64_t){});},
           "RX timeout allowed TX peer to reuse faulted session");
    check(boundary.iq_calls==calls && boundary.requests.size()==requests,"faulted stream touched hardware");
    d.peek(0);
}
void prepare_tx()
{
    constexpr uint32_t base=0x44a20100;
    boundary.registers[key(0x20,base)]=1;
    boundary.registers[key(0x20,base+4)]=7;
    boundary.registers[key(0x20,base+0x50)]=1000;
    boundary.alter=[](Packet&) {
        const auto& request=boundary.requests.back();
        if(request[5]!=0x20 || request[6]!=2 || word(request,12)!=0x44a2013c)return;
        auto& regs=boundary.registers;
        const uint32_t seq=++regs[key(0x20,0x44a20140)];
        regs[key(0x20,0x44a20144)]=seq;
        if(word(request,16)==1)regs[key(0x20,0x44a20108)]=1;
        if(word(request,16)==7)regs[key(0x20,0x44a20108)]=0;
    };
}
void test_timed_tx()
{
    boundary.reset();Device d(test_id);prepare_tx();
    sdr::api::U230TxStreamOptions options;
    options.packet_count=9;options.packets_per_dma=4;options.lead_ticks=1;
    auto result=d.transmitTxStream(options,[](uint8_t* bytes,size_t size,uint64_t first) {
        std::memset(bytes,int(first/510+1),size);
    });
    check(result.packets==9 && result.samples_per_channel==9*510 &&
          result.first_tick==1001 && result.last_tick==5590 && result.dma_count==3,
          "TX result lost sample/timestamp units across DMA");
    check(boundary.tx_packets==9 && boundary.iq_calls==3,"TX packet/DMA count");
    check(boundary.registers[key(0x20,0x44a20108)]==0,"TX session not flushed");
}
void test_timed_tx_queued()
{
    boundary.reset();Device d(test_id);prepare_tx();boundary.tx_queue_available=true;
    sdr::api::U230TxStreamOptions options;
    options.packet_count=9;options.packets_per_dma=4;options.queue_depth=3;options.lead_ticks=1;
    const auto result=d.transmitTxStream(options,[](uint8_t* bytes,size_t size,uint64_t first) {
        std::memset(bytes,int(first/510+1),size);
    });
    check(result.queued_dma && result.packets==9 && result.samples_per_channel==9*510,
          "queued TX was not selected/fully drained");
    check(result.first_tick==1001 && result.last_tick==5590 && result.dma_count==3,
          "queued TX packet timestamps/count changed");
    check(boundary.tx_pending.empty() && boundary.tx_memory.empty(),"completed TX ring was not closed");
}
void test_tx_failure_diagnostics()
{
    boundary.reset();Device d(test_id);prepare_tx();
    boundary.registers[key(0x20,0x44a20100)]=2;
    boundary.registers[key(0x20,0x44a20184)]=0x80000008;
    boundary.registers[key(0x20,0x44a20188)]=2468;
    boundary.tx_fault=true;
    sdr::api::U230TxStreamOptions options;
    options.packet_count=9;options.packets_per_dma=4;options.lead_ticks=1;
    try {
        d.transmitTxStream(options,[](uint8_t* bytes,size_t size,uint64_t first) {
            std::memset(bytes,int(first/510+1),size);
        });
        throw std::runtime_error("TX fault accepted");
    } catch(const std::exception& e) {
        const std::string text=e.what();
        check(text.find("TX_HOST")!=std::string::npos &&
              text.find("batch_first=8")!=std::string::npos &&
              text.find("fault_flags=0x80000008")!=std::string::npos &&
              text.find("fault_tick=2468")!=std::string::npos,
              ("TX failure lost host batch/FPGA first-fault diagnostics: "+text).c_str());
    }
}
void test_tx_timeout_ownership()
{
    boundary.reset();Device d(test_id);prepare_tx();boundary.iq_timeout=true;
    sdr::api::U230TxStreamOptions options;options.packet_count=1;
    throws([&] { d.transmitTxStream(options,[](uint8_t*,size_t,uint64_t){}); },"TX timeout accepted");
    const auto before=boundary.iq_calls;
    throws([&] { d.transmitTxStream(options,[](uint8_t*,size_t,uint64_t){}); },"TX timeout allowed DMA reuse");
    const auto requests=boundary.requests.size();
    throws([&]{d.receiveRxStream({});},"TX timeout allowed RX peer to reuse faulted session");
    check(boundary.requests.size()==requests,"faulted TX peer touched RX hardware");
    check(boundary.iq_calls==before,"TX timeout reissued DMA");
    check(d.peek(0)==0x30333255,"TX DMA fault lost control diagnostics");
}

#ifdef IQTAXI_HAS_U230_CANCEL
void prepare_ordered_tx_cleanup()
{
    prepare_tx();
    boundary.registers[key(0x20,0x44a20100)]=2;
    boundary.registers[key(0x20,0x44a20104)]=0x6f;
    boundary.tx_queue_available=boundary.tx_cancel_enabled=true;
    const auto normal=boundary.alter;
    boundary.alter=[normal](Packet& p){
        normal(p);
        const auto& req=boundary.requests.back();
        if(req[5]!=0x20 || req[6]!=2 || word(req,12)!=0x44a2013c)return;
        const auto op=word(req,16);
        boundary.tx_cleanup_trace.push_back(op);
        if(op==2 || op==8)boundary.registers[key(0x20,0x44a20108)]=0x21;
    };
}

void test_ordered_tx_cleanup_settlement()
{
    for (bool timeout : {true,false}) {
        boundary.reset();Device d(test_id);prepare_ordered_tx_cleanup();
        boundary.tx_cancel_timeouts=timeout ? 1 : 0;
        sdr::api::U230TxStreamOptions o;o.packet_count=0;o.packets_per_dma=1;o.queue_depth=2;
        const auto produce=[](uint8_t* p,size_t size,uint64_t){std::memset(p,0,size);};
        const auto fail=[&]{
            if(!boundary.tx_pending.empty())throw std::logic_error("injected after SUBMIT");
            return false;
        };
        const auto deadline=std::chrono::milliseconds(100);
        if(timeout) {
            throws<sdr::api::U230StateError>([&]{d.transmitTxUntilStopped(o,fail,deadline,produce);},
                                          "settlement timeout was not reported");
            check(boundary.tx_cleanup_trace==std::vector<unsigned>({7,6,1,6,2,100}),
                  "settlement timeout flushed or closed the TX session");
            check(boundary.tx_memory.size()==2 && boundary.tx_pending.size()==1,"unsettled mappings lost");
            const auto requests=boundary.requests.size();
            throws<sdr::api::U230StateError>([&]{d.transmitTxUntilStopped(o,[]{return true;},deadline,produce);},
                                          "unsettled generation was reused");
            check(boundary.requests.size()==requests,"reuse attempted control transactions");
        } else {
            throws<std::logic_error>([&]{d.transmitTxUntilStopped(o,fail,deadline,produce);},
                                     "cleanup replaced the original error");
            check(boundary.tx_cleanup_trace==std::vector<unsigned>({7,6,1,6,2,100,101,102,7}),
                  "snapshot, abort, settle, reap, close, flush order violated");
            check(boundary.tx_memory.empty() && boundary.tx_pending.empty(),"settled mappings retained");
        }
        check(d.peek(0)==0x30333255,"DMA failure lost control access");
    }
}

void test_ordered_tx_cleanup_rejects_bad_terminal()
{
    using Completion = fpga_rx_ring_req;
    using Mutate = void(*)(Completion&);
    struct Case { const char* description; Mutate mutate; };
    const Case cases[] = {
        {"terminal for a slot that was never submitted", [](Completion& r) { r.slot=1; }},
        {"short successful terminal", [](Completion& r) { r.error=0; r.length_dw=1023; }},
        {"cancelled terminal longer than the request", [](Completion& r) { r.length_dw=1025; }},
    };
    for (const auto& test : cases) {
        boundary.reset(); Device d(test_id); prepare_ordered_tx_cleanup();
        boundary.tx_cancel_terminal=test.mutate;
        sdr::api::U230TxStreamOptions options;
        options.packet_count=0;
        options.packets_per_dma=1;
        options.queue_depth=2;
        const auto produce=[](uint8_t* p,size_t size,uint64_t){ std::memset(p,0,size); };
        const auto fail_after_submit=[] {
            if (!boundary.tx_pending.empty()) throw std::logic_error("injected after SUBMIT");
            return false;
        };
        const auto deadline=std::chrono::milliseconds(100);
        throws<sdr::api::U230StateError>([&]{ d.transmitTxUntilStopped(options,fail_after_submit,deadline,produce); },
                                       test.description);
        check(boundary.tx_cleanup_trace==std::vector<unsigned>({7,6,1,6,2,100,101}),
              "invalid terminal allowed CLOSE or FLUSH");
        check(boundary.tx_memory.size()==2,"invalid terminal released DMA mappings");
        const auto requests=boundary.requests.size();
        throws<sdr::api::U230StateError>([&]{ d.transmitTxUntilStopped(options,[]{return true;},deadline,produce); },
                                       "invalid terminal allowed a new TX session");
        check(boundary.requests.size()==requests,"faulted TX issued another hardware command");
    }
}

void test_ordered_tx_cleanup_timeout_retries_same_generation()
{
    boundary.reset(); Device d(test_id); prepare_ordered_tx_cleanup();
    boundary.tx_cancel_timeouts=1;
    sdr::api::U230TxStreamOptions options;
    options.packet_count=0;
    options.packets_per_dma=1;
    options.queue_depth=2;
    const auto produce=[](uint8_t* p,size_t size,uint64_t){ std::memset(p,0,size); };
    const auto deadline=std::chrono::milliseconds(100);
    try {
        d.transmitTxUntilStopped(options,[]{ return !boundary.tx_pending.empty(); },deadline,produce);
        throw std::runtime_error("STOP hid the settlement timeout");
    } catch (const std::system_error& error) {
        check(error.code().value()==ETIMEDOUT,"STOP reported the wrong settlement error");
    }
    check(boundary.tx_cleanup_trace==std::vector<unsigned>({7,6,1,8,6,100,6,100,101,102,7}),
          "timeout cleanup did not settle and reap before closing and flushing");
    check(boundary.tx_generation==42 && boundary.tx_pending.empty() && boundary.tx_memory.empty(),
          "timeout cleanup did not release the original generation");
    const auto report=d.transmitTxUntilStopped(options,[]{return true;},deadline,produce);
    check(boundary.tx_generation==43 && report.packets==0 && boundary.tx_memory.empty(),
          "settled TX could not open a new generation");
}
#endif


void test_paired_duplex_modes()
{
    for(unsigned mask: {1u,2u,3u})for(bool tx_first: {false,true}) {
        boundary.reset();Device d(test_id);
        auto& regs=boundary.registers;
        regs[key(0x20,0x44a20000)]=2;regs[key(0x20,0x44a20004)]=0x1e03;
        regs[key(0x20,0x44a20100)]=2;regs[key(0x20,0x44a20104)]=0x1f;
        regs[key(0x20,0x44a20010)]=regs[key(0x20,0x44a20110)]=1;
        regs[key(0x20,0x44a20150)]=0xffffff00;regs[key(0x20,0x44a20154)]=1;
        unsigned mode_writes=0;
        boundary.alter=[&](Packet&) {
            const auto& req=boundary.requests.back();
            if(req[5]!=0x20 || req[6]!=2)return;
            const auto a=word(req,12),v=word(req,16);
            if(a==0x44a20010 || a==0x44a20110) {
                ++mode_writes;regs[key(0x20,0x44a20010)]=regs[key(0x20,0x44a20110)]=v;
            }
            if(a==0x44a2003c) {
                auto seq=++regs[key(0x20,0x44a20040)];regs[key(0x20,0x44a20044)]=seq;
                if(v==1){regs[key(0x20,0x44a20008)]=0x822;boundary.stream_packets=0;}
                if(v==7)regs[key(0x20,0x44a20008)]=0x800;
                if(v==6){regs[key(0x20,0x44a20078)]=boundary.stream_packets;regs[key(0x20,0x44a20068)]=1;}
            }
            if(a==0x44a2013c) {
                auto seq=++regs[key(0x20,0x44a20140)];regs[key(0x20,0x44a20144)]=seq;
                if(v==1)regs[key(0x20,0x44a20108)]=1;
                if(v==7)regs[key(0x20,0x44a20108)]=0;
            }
        };
        std::mutex gate_mutex;std::condition_variable gate;
        bool entered=false,release=false,finished=false;std::exception_ptr error;
        boundary.before_iq=[&](unsigned eng) {
            if(eng!=(tx_first?3u:2u))return;
            std::unique_lock<std::mutex> lock(gate_mutex);
            entered=true;gate.notify_all();gate.wait(lock,[&]{return release;});
        };
        sdr::api::U230RxStreamOptions rx;rx.channel_mask=mask;rx.packet_count=2;rx.packets_per_dma=1;rx.queue_depth=2;
        sdr::api::U230TxStreamOptions tx;tx.channel_mask=mask;tx.packet_count=2;tx.packets_per_dma=1;tx.lead_ticks=1;
        const uint64_t step=mask==3?510:1020;
        auto produce=[&](uint8_t* p,size_t n,uint64_t first){std::memset(p,int(first/step+1),n);};
        auto run_rx=[&]{auto r=d.receiveRxStream(rx);check(r.samples_per_channel==2*step,"paired RX tick count");};
        auto run_tx=[&]{auto r=d.transmitTxStream(tx,produce);check(r.samples_per_channel==2*step && r.first_tick==0x1ffffff01ull && r.last_tick==r.first_tick+2*step-1,"paired TX 64-bit timestamps");};
        std::thread worker([&] {
            try {if(tx_first)run_tx();else run_rx();}catch(...){error=std::current_exception();}
            std::lock_guard<std::mutex> lock(gate_mutex);finished=true;gate.notify_all();
        });
        const auto unblock=[&]{ {std::lock_guard<std::mutex> lock(gate_mutex);release=true;gate.notify_all();}worker.join(); };
        try {
            {std::unique_lock<std::mutex> lock(gate_mutex);
             check(gate.wait_for(lock,std::chrono::seconds(2),[&]{return entered || finished;}) && entered,"first direction did not start");}
            check(mode_writes==1,"first direction did not set one common mode");
            const auto requests=boundary.requests.size();const auto calls=boundary.iq_calls;
            if(tx_first) {
                rx.channel_mask=mask==1?2:1;throws(run_rx,"mismatched RX mask accepted");rx.channel_mask=mask;
                rx.sample_rate_hz=30720000;throws(run_rx,"mismatched RX rate accepted");rx.sample_rate_hz=61440000;
            } else {
                tx.channel_mask=mask==1?2:1;throws(run_tx,"mismatched TX mask accepted");tx.channel_mask=mask;
                tx.sample_rate_hz=30720000;throws(run_tx,"mismatched TX rate accepted");tx.sample_rate_hz=61440000;
            }
            check(boundary.requests.size()==requests && boundary.iq_calls==calls,"rejected peer touched hardware/DMA");
#ifdef IQTAXI_HAS_U230_CANCEL
            if (!tx_first) {
                regs[key(0x20,0x44a20104)]=0x7f;
                boundary.tx_queue_available=boundary.tx_cancel_enabled=true;
                boundary.tx_setup_error=ENOMEM;
                auto ordered=tx;
                ordered.packet_count=0;
                ordered.lead_ticks=12288000;
                const auto deadline=std::chrono::milliseconds(100);
                const auto try_tx=[&]{ return d.transmitTxUntilStopped(ordered,[]{return true;},deadline,produce); };
                const auto pending_rx=boundary.ring_pending;
                try {
                    try_tx();
                    throw std::runtime_error("ordered TX setup hid ENOMEM");
                } catch (const std::system_error& e) {
                    check(e.code().value()==ENOMEM,"ordered TX setup returned the wrong errno");
                }
                for (auto it=boundary.requests.begin()+requests; it!=boundary.requests.end(); ++it)
                    check((*it)[5]!=0x20 || (*it)[6]!=2,"TX ENOMEM wrote an IQ control register");
                check(boundary.ring_pending==pending_rx && !pending_rx.empty() &&
                      boundary.tx_memory.empty(),"TX ENOMEM disturbed the running RX or retained TX memory");
                boundary.tx_setup_error=0;
                check(try_tx().packets==0 && boundary.tx_memory.empty(),"ordered TX retry failed while RX active");
                boundary.tx_queue_available=false;
            }
#endif
            if(tx_first)run_rx();else run_tx();
            check(mode_writes==1,"joining peer rewrote live common mode");
        }catch(...) {unblock();throw;}
        unblock();if(error)std::rethrow_exception(error);
        check(boundary.ring_memory.empty() && boundary.tx_memory.empty(),"paired session retained ring");
    }
}

void test_device_time_service()
{
    boundary.reset(); Device device(test_id);
    auto& regs=boundary.registers;
    throws([&]{device.getTimeSnapshot();},"old time ABI accepted");
    regs[key(0x20,0x44a20200)]=1;regs[key(0x20,0x44a20204)]=63;
    regs[key(0x20,0x44a20208)]=4;
    regs[key(0x20,0x44a20230)]=0xfffffff0;regs[key(0x20,0x44a20234)]=9;
    regs[key(0x20,0x44a20238)]=7;regs[key(0x20,0x44a2023c)]=123;
    regs[key(0x20,0x44a20240)]=2;regs[key(0x20,0x44a20244)]=19;
    regs[key(0x20,0x44a20248)]=10; // GPS source + last PPS valid
    std::vector<uint32_t> commands;
    boundary.alter=[&](Packet&) {
        const auto& req=boundary.requests.back();
        if(req[5]!=0x20 || word(req,12)!=0x44a2021c || req[6]!=2)return;
        const auto op=word(req,16);commands.push_back(op);
        regs[key(0x20,0x44a20224)]=++regs[key(0x20,0x44a20220)];
    };
    auto snap=device.getTimeSnapshot();
    check(snap.tick==0x9fffffff0ULL && snap.epoch==7 && snap.last_pps_tick==0x20000007bULL &&
          snap.pps_count==19 && snap.last_pps_valid && !snap.armed &&
          snap.source==sdr::api::U230PpsSource::Gps,"time bundle decode/coherence");
    device.setTimeNow(0x123456789abcdef0ULL);
    check(regs[key(0x20,0x44a20214)]==0x9abcdef0 && regs[key(0x20,0x44a20218)]==0x12345678,"torn target staging");
    device.setPpsSource(sdr::api::U230PpsSource::External);
    check(regs[key(0x20,0x44a20210)]==1,"source staging");
    device.setTimeNextPps(42);device.cancelTimeNextPps();
    check(commands==std::vector<uint32_t>({1,2,5,3,4}),"time command order or extra PPS wait");
    const auto before=commands.size();regs[key(0x20,0x44a20208)]=6;
    throws([&]{device.setTimeNow(0);},"armed time overwrite accepted");
    throws([&]{device.setPpsSource(sdr::api::U230PpsSource::Disabled);},"armed source overwrite accepted");
    check(commands.size()==before,"rejected time command was submitted");
    const auto iq_before=boundary.iq_calls;
    sdr::api::U230RxStreamOptions rx;
    throws([&]{device.receiveRxStream(rx);},"armed RX stream allocated DMA");
    sdr::api::U230TxStreamOptions tx;
    throws([&]{device.transmitTxStream(tx,[](uint8_t*,std::size_t,uint64_t){});},"armed TX stream allocated DMA");
    check(boundary.iq_calls==iq_before && boundary.ring_memory.empty() && boundary.tx_memory.empty(),"armed start touched DMA");
    regs[key(0x20,0x44a20208)]=2; // lost RF readiness must not prevent cancellation
    device.cancelTimeNextPps(); // explicitly legal while armed
    throws<std::invalid_argument>([&]{device.setPpsSource(static_cast<sdr::api::U230PpsSource>(4));},"invalid source accepted");
    regs[key(0x20,0x44a20208)]=4;regs[key(0x20,0x44a20204)]=15;
    throws([&]{device.setPpsSource(sdr::api::U230PpsSource::Gps);},"unrouted GPS advertised");
    boundary.alter={};
}

void test_reference_service()
{
    using namespace sdr::api;
    boundary.reset(); Device d(test_id); auto& r=boundary.registers;
    throws([&]{d.getReferenceStatus();},"old bit accepted reference ABI");
    r[key(0x20,0x44a20300)]=1;r[key(0x20,0x44a20304)]=23;r[key(0x20,0x44a20308)]=2;
    r[key(0x20,0x44a20200)]=1;r[key(0x20,0x44a20204)]=255;r[key(0x20,0x44a20208)]=4;
    r[key(0x20,0x44a20330)]=0x2f;r[key(0x20,0x44a20334)]=9;
    r[key(0x20,0x44a20338)]=42580;r[key(0x20,0x44a2033c)]=40000001;
    r[key(0x20,0x44a20340)]=1;r[key(0x20,0x44a20344)]=uint32_t(-1);
    boundary.alter=[&](Packet&) {
        const auto& q=boundary.requests.back();if(q[5]!=0x20||q[6]!=2)return;
        auto a=word(q,12);
        if(a==0x44a2031c){r[key(0x20,0x44a20324)]=++r[key(0x20,0x44a20320)];if(word(q,16)==2)++r[key(0x20,0x44a2030c)];}
        if(a==0x44a2021c)r[key(0x20,0x44a20224)]=++r[key(0x20,0x44a20220)];
    };
    check(d.getClockSources().size()==3 && d.getTimeSources().size()==4,"source capability list");
    U230ReferenceConfig cfg;cfg.clock_source=U230ClockSource::External10MHz;
    const auto before=boundary.requests.size();
    throws([&]{d.setSyncSource(cfg,U230PpsSource::Gps);},"absent external10M accepted");
    for(size_t i=before;i<boundary.requests.size();++i)check(boundary.requests[i][6]!=2,"unsupported source changed staging");
    cfg.clock_source=U230ClockSource::GpsPps;cfg.mode=U230ReferenceMode::Automatic;
    auto generation=d.setSyncSource(cfg,U230PpsSource::Internal);
    check(generation==1 && r[key(0x20,0x44a2036c)]==3 && r[key(0x20,0x44a20318)]==42580,"combined source staging");
    auto s=d.getReferenceStatus();check(s.source_present && s.control_locked && s.dac_code_known && !s.holdover &&
        s.raw16==42580 && s.phase_error==-1 && s.frequency_error==1 && s.reference_clock_alive,"reference snapshot decode");
    check(d.waitReferenceLocked(std::chrono::milliseconds(0)).control_locked,"already locked wait");
    r[key(0x20,0x44a20330)]=0x30;
    throws([&]{d.waitReferenceLocked(std::chrono::milliseconds(0));},"lock timeout accepted holdover");
    throws([&]{d.waitReferenceLocked(std::chrono::seconds(1),[]{return true;});},"cancelled wait succeeded");
    r[key(0x20,0x44a20208)]=6;const auto seq=r[key(0x20,0x44a20320)];
    throws([&]{d.setSyncSource(cfg,U230PpsSource::Gps);},"armed allowed reference change");
    check(r[key(0x20,0x44a20320)]==seq,"armed reference submitted");
    r[key(0x20,0x44a20208)]=4;r[key(0x20,0x44a20250)]=4;r[key(0x20,0x44a20238)]=7;
    auto token=d.armTimeNextPps(0x123456789abcdef0ULL);
    check(token.applied_count==5 && token.epoch==8,"time token lost epoch/count");
    throws([&]{d.waitTimeApplied(token,std::chrono::milliseconds(0));},"ARMED mistaken for APPLIED");
    r[key(0x20,0x44a20250)]=5;r[key(0x20,0x44a20254)]=0x9abcdef0;r[key(0x20,0x44a20258)]=0x12345678;r[key(0x20,0x44a2025c)]=8;
    check(d.waitTimeApplied(token,std::chrono::milliseconds(0)).applied_tick==token.target_tick,"applied record lost");
    check(u230NanosecondsToTicks(1000000000,61440000)==61440000 && u230TicksToNanoseconds(61440000,61440000)==1000000000,"tick units");
    throws<std::invalid_argument>([]{u230NanosecondsToTicks(1,0);},"zero rate accepted");
    throws<std::overflow_error>([]{u230TicksToNanoseconds(UINT64_MAX,1);},"time conversion overflow");
}

void test_scheduled_rx_stream()
{
    boundary.reset();Device d(test_id);prepare_stream();
    auto& r=boundary.registers;
    sdr::api::U230RxStreamOptions o;o.packet_count=2;o.packets_per_dma=2;o.timed_start=true;o.start_tick=1000;
    throws([&]{d.receiveRxStream(o);},"old image accepted timed RX");
    check(boundary.ring_memory.empty() && boundary.iq_calls==0,"unsupported timed RX touched DMA");
    r[key(0x20,0x44a20004)]|=0x2000;
    r[key(0x20,0x44a20200)]=1;r[key(0x20,0x44a20204)]=63;r[key(0x20,0x44a20208)]=4;
    auto previous=boundary.alter;bool timed=false;
    boundary.alter=[&](Packet& p){
        previous(p);const auto& q=boundary.requests.back();
        if(q[5]!=0x20 || q[6]!=2)return;
        if(word(q,12)==0x44a2021c)r[key(0x20,0x44a20224)]=++r[key(0x20,0x44a20220)];
        if(word(q,12)==0x44a2003c && word(q,16)==3){timed=true;boundary.stream_packets=0;r[key(0x20,0x44a20008)]=0x840;}
    };
    o.start_tick=0;
    throws<std::invalid_argument>([&]{d.receiveRxStream(o);},"past target accepted");
    o.start_tick=uint64_t(o.sample_rate_hz)*4+1;
    throws<std::invalid_argument>([&]{d.receiveRxStream(o);},"unbounded scheduled wait accepted");
    check(boundary.ring_memory.empty() && boundary.iq_calls==0,"invalid target allocated DMA");
    o.start_tick=1000;auto result=d.receiveRxStream(o);
    check(timed && result.first_tick==1000 && r[key(0x20,0x44a20028)]==1000 && r[key(0x20,0x44a2002c)]==0,"timed command/staging/report");
    auto normal=boundary.alter;
    boundary.alter=[&](Packet& p){
        normal(p);const auto& q=boundary.requests.back();
        if(q[5]==0x20 && q[6]==2 && word(q,12)==0x44a2003c && word(q,16)==3)
            r[key(0x20,0x44a20048)]=2;
    };
    const auto before_dma=boundary.iq_calls;
    throws([&]{d.receiveRxStream(o);},"source late accepted after ring submission");
    check(boundary.iq_calls==before_dma && !boundary.ring_pending.empty(),"late startup reaped/reused posted DMA");
    const auto before_retry=boundary.requests.size();
    throws([&]{d.receiveRxStream(o);},"source late session reused without recovery");
    check(boundary.requests.size()==before_retry,"fault isolation issued hardware requests");
    boundary.alter={};
}

void test_concurrent_transactions()
{
    boundary.reset();
    Device device(test_id);
    boundary.overlap_probe = true;
    constexpr unsigned workers = 8, per_worker = 12;
    std::mutex gate_mutex; std::condition_variable gate;
    unsigned waiting = 0; bool start = false;
    std::array<std::exception_ptr, workers> errors{};
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < workers; ++i) threads.emplace_back([&, i] {
        try {
            {
                std::unique_lock<std::mutex> lock(gate_mutex);
                ++waiting; gate.notify_all(); gate.wait(lock, [&] { return start; });
            }
            for (unsigned n = 0; n < per_worker; ++n)
                check(device.peek(0) == 0x30333255, "concurrent read crossed");
        } catch (...) { errors[i] = std::current_exception(); }
    });
    {
        std::unique_lock<std::mutex> lock(gate_mutex);
        gate.wait(lock, [&] { return waiting == workers; }); start = true; gate.notify_all();
    }
    for (auto& thread : threads) thread.join();
    check(boundary.max_in_flight == 1, "overlapping H2C/C2H transactions");
    for (auto error : errors) if (error) std::rethrow_exception(error);
    check(boundary.requests.size() == 1 + workers * per_worker, "lost concurrent requests");
    for (unsigned i = 0; i < boundary.requests.size(); ++i)
        check(word(boundary.requests[i], 8) == i+1, "sequence not serialized");
}
} // namespace

extern "C" fpga_t* fpga_open(int id)
{
    std::lock_guard<std::mutex> lock(boundary.mutex);
    ++boundary.opens; boundary.selected_id = id; return new fpga_t{id};
}
extern "C" void fpga_close(fpga_t* fpga)
{
    std::lock_guard<std::mutex> lock(boundary.mutex);
    if (fpga) {
        if (boundary.check_close_lease) {
            const auto path = "/run/lock/iqtaxi-u230-" + std::to_string(fpga->id) + ".lock";
            const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW);
            if (fd >= 0) {
                boundary.close_kept_lease = ::flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK;
                (void)::close(fd);
            }
        }
        ++boundary.closes;
        delete fpga;
    }
}
extern "C" int fpga_bl_h2c_ch(fpga_t* fpga, unsigned channel, unsigned int* data, unsigned count, long long timeout)
{
    std::unique_lock<std::mutex> lock(boundary.mutex);
    if (channel == 2) {
        const unsigned op = data[0] >> 24;
        check(fpga && count == (op == 0x11 ? 68 : 4) && timeout > 0, "wrong Flash H2C length");
        std::copy_n(data, 4, boundary.flash_request.begin());
        ++boundary.flash_h2c;
        if (op == 0x10 || op == 0x11) {
            check(boundary.flash_program_profile && data[2] >= 0x1001000 && data[2] < 0x1003000,
                  "mutation outside mock Flash write region");
            const auto offset = data[2] - 0x1001000;
            if (op == 0x10) {
                std::fill_n(boundary.flash_data.begin() + offset, 4096, 0xff);
                ++boundary.flash_erases;
            } else {
                for (unsigned i = 0; i < 256; ++i)
                    boundary.flash_data[offset+i] &= uint8_t(data[4 + i/4] >> (8 * (i%4)));
                ++boundary.flash_programs;
                if (boundary.flash_fail_verify) boundary.flash_data[offset] ^= 1;
            }
        }
        return count;
    }
    check(fpga && channel == 0 && count == 8 && timeout > 0, "wrong H2C ABI");
    Packet request{}; std::memcpy(request.data(), data, 32);
    check(request[0] == 'U' && request[1] == '2' && request[2] == '3' && request[3] == 'C' && request[4] == 1, "bad request header");
    boundary.requests.push_back(request); boundary.pending.push_back(request);
    ++boundary.in_flight;
    boundary.max_in_flight = std::max(boundary.max_in_flight, boundary.in_flight);
    boundary.cv.notify_all();
    if (boundary.overlap_probe && boundary.requests.size() == 2)
        boundary.cv.wait_for(lock, std::chrono::milliseconds(150), [] { return boundary.max_in_flight > 1; });
    if (boundary.h2c_throw) throw std::runtime_error("injected H2C exception");
    errno = EIO; return boundary.h2c_result;
}
extern "C" int fpga_bl_c2h_ch(fpga_t* fpga, unsigned channel, unsigned int* data, unsigned count, long long timeout)
{
    std::lock_guard<std::mutex> lock(boundary.mutex);
    if (channel == 2) {
        const unsigned op = boundary.flash_request[0] >> 24;
        check(fpga && count == (op >= 0x10 ? 4 : 1028) && timeout > 0, "wrong Flash C2H length");
        ++boundary.flash_c2h;
        std::fill_n(data, count, 0xd4c3b2a1);
        data[0] = 0x00014655 | (boundary.flash_status << 24);
        data[1] = boundary.flash_request[1] ^ unsigned(boundary.flash_bad_seq);
        data[2] = boundary.flash_request[2];
        data[3] = boundary.flash_status ? 0 : boundary.flash_request[3];
        if (boundary.flash_program_profile) {
            if (op == 0x12) {
                data[2] = 0x1001000;
                data[3] = 0x1003000;
            } else if (op == 1) {
                data[4] = 0x001920c2;
            } else if (op == 2) {
                // Write-profile SFDP fields from the 32 MiB device on the board.
                std::fill_n(data + 4, 128, 0xffffffff);
                data[4] = 0x50444653;
                data[5] = 0xff010106;
                data[6] = 0x10010600;
                data[7] = 0xff000030;
                data[8] = 0x02010084;
                data[9] = 0xff0000c0;
                data[17] = 0x0fffffff;
                data[23] = 0x520f200c;
                data[26] = 0xdb039f82;
                data[52] = 0xffff8f7f;
                data[53] = 0xffdc5c21;
            } else if (op == 4) {
                const auto offset = data[2] - 0x1001000;
                check(offset + 4096 <= boundary.flash_data.size(), "bad verification address");
                std::fill_n(data + 4, 1024, 0);
                for (unsigned i = 0; i < 4096; ++i)
                    data[4+i/4] |= uint32_t(boundary.flash_data[offset+i]) << (8*(i%4));
            }
        }
        return count;
    }
    check(fpga && channel == 0 && count == 8 && timeout > 0, "wrong C2H ABI");
    ++boundary.c2h_calls;
    check(!boundary.pending.empty(), "C2H without H2C");
    const auto request = boundary.pending.front(); boundary.pending.pop_front(); --boundary.in_flight;
    Packet response{{'U','2','3','R',1,request[5],0,0}};
    put(response, 8, word(request, 8)); response[12] = request[6]; response[13] = request[7];
    const auto address = word(request, 12);
    if (request[5] == 0 && request[6] == 1) {
        put(response, 16, 0x30333255); put(response, 20, 0x20261107);
        put(response, 24, boundary.caps); put(response, 28, word(request, 16));
    } else if (request[6] == 2) {
        boundary.registers[key(request[5], address)] = word(request, 16);
        put(response, 16, word(request, 16));
    } else {
        put(response, 16, request[5] == 1 && address == 0 ? 0x30333255 : boundary.registers[key(request[5], address)]);
    }
    if (boundary.alter) boundary.alter(response);
    std::memcpy(data, response.data(), 32);
    if (boundary.c2h_throw) throw std::runtime_error("injected C2H exception");
    errno = ETIMEDOUT; return boundary.c2h_result;
}

extern "C" void* fpga_dma_buffer_map(fpga_t*,unsigned ch,unsigned eng) {
    check(ch==1 && (eng==2 || eng==3),"wrong IQ mapping");return eng==3 ? boundary.tx_mapped.data() : boundary.mapped.data();
}
extern "C" int fpga_dma_ch_mapped(fpga_t*,unsigned ch,unsigned eng,unsigned length,long long timeout) {
    check(ch==1 && (eng==2 || eng==3) && timeout>0,"wrong IQ DMA ABI");
    if(boundary.before_iq)boundary.before_iq(eng);
    ++boundary.iq_calls;
    if(boundary.iq_timeout){errno=ETIMEDOUT;return -1;}
    if(eng==3) {
        using namespace sdr::driver::u230;
        auto& regs=boundary.registers;
        check(regs[key(0x20,0x44a20108)]==1,"H2C submitted before TX START");
        for(unsigned offset=0;offset<length*4;offset+=4096) {
            auto* packet=boundary.tx_mapped.data()+offset;
            const auto header=decode_iq_header(packet,4096,true);
            if(!boundary.tx_packets)boundary.tx_first=header.timestamp;
            check(header.seq==boundary.tx_packets && header.timestamp==boundary.tx_first+uint64_t(boundary.tx_packets)*(regs[key(0x20,0x44a20110)]==3?510:1020),
                  "TX header seq/timestamp discontinuity");
            for(unsigned b=16;b<4096;++b)
                check(packet[b]==uint8_t(boundary.tx_packets+1),"TX producer payload reused incorrectly");
            ++boundary.tx_packets;
        }
        const uint64_t samples=uint64_t(boundary.tx_packets)*(regs[key(0x20,0x44a20110)]==3?510:1020);
        regs[key(0x20,0x44a20160)]=uint32_t(samples);
        regs[key(0x20,0x44a20164)]=uint32_t(boundary.tx_first);
        regs[key(0x20,0x44a20168)]=uint32_t(boundary.tx_first>>32);
        regs[key(0x20,0x44a2016c)]=uint32_t(boundary.tx_first+samples-1);
        regs[key(0x20,0x44a20170)]=uint32_t((boundary.tx_first+samples-1)>>32);
        regs[key(0x20,0x44a20174)]=boundary.tx_packets;
        if(boundary.tx_packets==regs[key(0x20,0x44a20120)])regs[key(0x20,0x44a20108)]=5;
        if(boundary.tx_fault && boundary.tx_packets==regs[key(0x20,0x44a20120)]) {
            regs[key(0x20,0x44a20108)]=9;
            regs[key(0x20,0x44a20148)]=2;
        }
        return length;
    }
    using namespace sdr::driver::u230;
    auto& stream_regs=boundary.registers;
    if(stream_regs[key(0x20,0x44a20000)]==2) {
        const auto channels=stream_regs[key(0x20,0x44a20010)]==3 ? 2 : 1;
        for(unsigned offset=0;offset<length*4;offset+=4096){
            encode_iq_header(boundary.mapped.data()+offset,false,{4096,0xa0,uint16_t(boundary.stream_packets),1000ull+boundary.stream_packets*(1020/channels)});
            ++boundary.stream_packets;
        }
        if(boundary.stream_packets==stream_regs[key(0x20,0x44a20020)])stream_regs[key(0x20,0x44a20008)]=0x870;
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        return length;
    }
    using namespace sdr::driver::u230;
    auto& regs=boundary.registers;const auto n=regs[key(0x20,0x44a20020)];
    const auto max=(regs[key(0x20,0x44a20018)]-16)/4;
    size_t out=0;unsigned samples=0;uint16_t seq=0;
    while(samples<n){auto count=std::min(max,n-samples);auto bytes=count*4+16;
        encode_iq_header(boundary.mapped.data()+out,false,{bytes,0xa0,seq++,1000+samples});
        out+=bytes;samples+=count;}
    check(out==length*4,"wrong requested IQ length");regs[key(0x20,0x44a20008)]=0x70;
    return length;
}

void test_cancel_compatibility()
{
    boundary.reset();Device d(test_id);
    const auto count=boundary.requests.size();
    throws<std::invalid_argument>([&]{d.cancelDmaRing(false,0,std::chrono::milliseconds(10));},"zero generation accepted");
    throws<std::invalid_argument>([&]{d.abortTxAtDacBoundary(std::chrono::milliseconds(0));},"zero abort deadline accepted");
    throws<std::system_error>([&]{d.getDmaRingStatus(false);},"old driver cancellation fabricated");
    check(boundary.requests.size()==count,"invalid cancel issued control DMA");
    throws<std::system_error>([&]{d.abortTxAtDacBoundary(std::chrono::milliseconds(10));},"old bit accepted DAC abort");
}
#ifdef IQTAXI_HAS_U230_RX_RECOVERY
void test_rx_reopen()
{
    boundary.reset();
    Device device(test_id);
    auto reg=[](unsigned off)->uint32_t& { return boundary.registers[key(0x20,0x44a20000+off)]; };
    unsigned writes=0;
    boundary.alter=[&](Packet&) {
        const auto& req=boundary.requests.back();
        if (req[5]!=0x20 || req[6]!=2) return;
        ++writes;
        const auto command=word(req,16);
        check(boundary.recover_guarded && word(req,12)==0x44a2003c &&
              ((command==7 && reg(8)==0x874) || (command==9 && reg(8)==0x888)),
              "wrong command or unguarded restart");
        reg(0x44)=++reg(0x40);
        reg(8)=0x1800; reg(0xc)=reg(0x64)=0;
    };
    const auto refused=[&] {
        throws<sdr::api::U230StateError>([&]{device.prepareRxRestart();},"unsafe reopen succeeded");
        check(!writes && !boundary.recover_guarded,"unsafe reopen modified hardware");
    };
    reg(0)=2; reg(4)=0xee03; reg(0x100)=2;
    device.prepareRxRestart();
    for (auto state : {0x11u,0x22u,0x30u,0x40u}) { reg(8)=state; refused(); }
    reg(8)=0x874; reg(0x64)=1; refused();
    reg(0x64)=0; reg(0)=99; refused();
    reg(0)=2; reg(0x108)=1; refused();
    reg(0x108)=0; reg(0x200)=1; reg(0x208)=2; refused();
    reg(0x208)=4;
    boundary.recover_guard_error=EBUSY;
    throws<std::system_error>([&]{device.prepareRxRestart();},"retained DMA allowed FLUSH");
    check(!writes && !boundary.recover_guarded,"failed guard changed RX");
    boundary.recover_guard_error=0;
    device.prepareRxRestart();
    check(writes==1 && !boundary.recover_guarded,"drained RX not flushed");
    reg(8)=0x888; reg(0xc)=1; reg(0x64)=16; reg(0x6c)=123;
    device.prepareRxRestart();
    device.prepareRxRestart();
    check(writes==2 && !boundary.recover_guarded,"fault recovery not idempotent");
}

void test_rx_recovery()
{
    using namespace std::chrono_literals;
    boundary.reset();
    Device device(test_id);
    auto reg=[](unsigned off)->uint32_t& { return boundary.registers[key(0x20,0x44a20000+off)]; };
    reg(0)=2; reg(4)=0x603; reg(8)=0x888; reg(0xc)=1; reg(0x64)=4; reg(0x6c)=123;
    auto rejected=[&](int code) {
        try { (void)device.recoverRx(20ms); }
        catch (const std::system_error& e) { check(e.code().value()==code,"wrong RX recovery error"); return; }
        throw std::runtime_error("RX recovery should have been rejected");
    };
    rejected(EOPNOTSUPP);
    reg(4)|=0x8000;
    throws<sdr::api::U230StateError>([&]{device.writeAxi32(0x44a2003c,9);},"raw recovery bypassed the DMA guard");
    boundary.recover_guard_error=ENOTTY;
    rejected(EOPNOTSUPP);
    boundary.recover_guard_error=EBUSY;
    rejected(EBUSY);
    check(!boundary.recover_guarded && reg(0x40)==0 && reg(0xc)==1,"guard refusal altered RX");
    boundary.recover_guard_error=0;
    unsigned recover_writes=0;
    boundary.alter=[&](Packet&) {
        const auto& req=boundary.requests.back();
        if(req[5]!=0x20 || req[6]!=2) return;
        check(word(req,12)==0x44a2003c && word(req,16)==9 && boundary.recover_guarded,
              "unexpected write or missing RX DMA guard");
        ++recover_writes; ++reg(0x40); reg(8)=0x891;
    };
    rejected(ETIMEDOUT);
    check(!boundary.recover_guarded && recover_writes==1 && reg(0xc)==1,"timeout pretended to clear RX");
    reg(0x44)=reg(0x40); reg(8)=0x1800; reg(0xc)=0; reg(0x64)=0; reg(0x6c)=0;
    const auto report=device.recoverRx(20ms);
    check(recover_writes==1 && !boundary.recover_guarded && report.error_code==1 &&
          report.first_error_tick==123 && report.pending_packets==4,"RX retry lost the pre-recovery snapshot");
}

void test_rx_recovery_dma_settlement()
{
    using namespace std::chrono_literals;
    boundary.reset();
    Device device(test_id);
    prepare_stream();
    auto reg=[](unsigned off)->uint32_t& { return boundary.registers[key(0x20,0x44a20000+off)]; };
    reg(4)|=0x8000;
    auto original=boundary.alter;
    unsigned recover_writes=0;
    boundary.alter=[&](Packet& p) {
        original(p);
        const auto& req=boundary.requests.back();
        if(req[5]!=0x20 || req[6]!=2 || word(req,12)!=0x44a2003c || word(req,16)!=9) return;
        check(boundary.recover_guarded && boundary.ring_memory.empty(),"RX hold released before DMA settlement");
        ++recover_writes;reg(8)=0x1800;reg(0xc)=0;reg(0x64)=0;
    };
    sdr::api::U230RxStreamOptions options;
    options.packet_count=4;options.packets_per_dma=4;
    boundary.before_iq=[&](unsigned eng) {
        check(eng==2,"unexpected TX request in RX fault simulation");
        reg(8)=0x888;reg(0xc)=1;reg(0x64)=4;boundary.iq_timeout=true;
    };
    throws<std::system_error>([&]{device.receiveRxStream(options);},"RX DMA fault was not reported");
    boundary.before_iq={}; boundary.iq_timeout=false;
    check(!boundary.ring_pending.empty(),"failed DMA was already reaped");
    boundary.rx_cancel_timeouts=1;
    throws<std::system_error>([&]{device.recoverRx(100ms);},"unsettled RX recovered");
    check(recover_writes==0 && !boundary.recover_guarded && reg(0xc)==1 &&
          !boundary.ring_pending.empty() && !boundary.ring_memory.empty(),"DMA timeout cleared fault or released buffers");
    const auto report=device.recoverRx(100ms);
    check(recover_writes==1 && boundary.rx_cancel_calls==2 && report.error_code==1,"recovery did not wait for original DMA");
    check(device.receiveRxStream(options).packets==4,"same IQTAXI session did not reopen after recovery");
}

extern "C" int fpga_rx_recovery_guard(fpga_t*, unsigned acquire)
{
    if (boundary.recover_guard_error) { errno=boundary.recover_guard_error; return -1; }
    check(boundary.recover_guarded != bool(acquire), "RX guard ownership mismatch");
    boundary.recover_guarded = acquire;
    return 0;
}
#endif

int main()
{
    unsigned passed = 0, failed = 0;
    const auto run = [&](const char* name, auto test) {
        try { test(); ++passed; std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& e) { ++failed; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; }
    };
    run("cancel_compatibility",test_cancel_compatibility);
    run("local_and_identity", test_local_and_identity);
    run("lease_during_driver_close", test_lease_during_driver_close);
    run("flash_dma_channel", test_flash_dma_channel);
    run("flash_update_and_gps", test_flash_update_and_gps);
    run("remote_status_keeps_local", test_remote_status_keeps_local);
    run("peripheral_routing_and_validation", test_peripheral_routing_and_validation);
    run("capability_missing_before_dma", test_capability_missing_before_dma);
    run("peripheral_status_and_echo", test_peripheral_status_and_echo);
    run("corrupt_identity_closes", test_corrupt_identity_closes);
    run("transport_closes", test_transport_closes);
    run("bounded_capture", test_bounded_capture);
    run("capture_timeout_ownership", test_capture_timeout_ownership);
    run("radio_timeout_ownership", test_radio_timeout_ownership);
    run("continuous_stream", test_continuous_stream);
    run("stream_dma_fault_ownership", test_stream_dma_fault_ownership);
    run("timed_tx",test_timed_tx);
    run("timed_tx_queued",test_timed_tx_queued);
    run("tx_timeout_ownership",test_tx_timeout_ownership);
#ifdef IQTAXI_HAS_U230_CANCEL
    run("ordered_tx_cleanup_settlement",test_ordered_tx_cleanup_settlement);
    run("ordered_tx_cleanup_rejects_bad_terminal",test_ordered_tx_cleanup_rejects_bad_terminal);
    run("ordered_tx_cleanup_timeout_retries_same_generation",test_ordered_tx_cleanup_timeout_retries_same_generation);
#endif
    run("tx_failure_diagnostics",test_tx_failure_diagnostics);
    run("paired_duplex_modes",test_paired_duplex_modes);
    run("rx_only_legacy_capabilities",test_rx_only_legacy_capabilities);
    run("device_time_service",test_device_time_service);
    run("reference_service",test_reference_service);
    run("scheduled_rx_stream",test_scheduled_rx_stream);
#ifdef IQTAXI_HAS_U230_RX_RECOVERY
    run("rx_reopen",test_rx_reopen);
    run("rx_recovery",test_rx_recovery);
    run("rx_recovery_dma_settlement",test_rx_recovery_dma_settlement);
#endif
    run("concurrent_transactions", test_concurrent_transactions);
    std::cout << "U230_PERIPHERAL_CONTROL passed=" << passed << " failed=" << failed << '\n';
    return failed ? 1 : 0;
}

extern "C" int fpga_rx_ring_setup(fpga_t*, unsigned channel, unsigned slots, unsigned bytes) {
    check(channel==1 && boundary.ring_memory.empty(), "wrong/busy ring setup");
    boundary.ring_memory.resize(slots, std::vector<uint8_t>(bytes)); return 0;
}
extern "C" void* fpga_rx_ring_buffer(fpga_t*, unsigned slot) { return boundary.ring_memory.at(slot).data(); }
extern "C" int fpga_rx_ring_submit(fpga_t*, unsigned slot, unsigned words) {
    check(slot < boundary.ring_memory.size(), "invalid submitted slot");
    for(auto entry:boundary.ring_pending) check(entry.first!=slot,"duplicate in-flight slot");
    boundary.ring_pending.emplace_back(slot,words);return 0;
}
extern "C" int fpga_rx_ring_reap(fpga_t* fpga, fpga_rx_ring_req* req, unsigned timeout) {
    check(!boundary.ring_pending.empty(),"reap without request");
    auto entry=boundary.ring_pending.front();
    auto result=fpga_dma_ch_mapped(fpga,1,2,entry.second,timeout);
    if(result<0)return result;
    boundary.ring_pending.pop_front();
    std::memcpy(boundary.ring_memory[entry.first].data(),boundary.mapped.data(),result*4);
    *req={};req->slot=entry.first;req->length_dw=result;return 0;
}
extern "C" int fpga_rx_ring_close(fpga_t*) {
    if(!boundary.ring_pending.empty()){errno=EBUSY;return -1;}
    boundary.ring_memory.clear();return 0;
}

extern "C" int fpga_tx_ring_setup(fpga_t*,unsigned ch,unsigned slots,unsigned bytes) {
    if (boundary.tx_setup_error) { errno=boundary.tx_setup_error; return -1; }
    if(!boundary.tx_queue_available){errno=EOPNOTSUPP;return -1;}
    check(ch==1 && slots>=2,"wrong TX queue setup");
    check(boundary.tx_memory.empty(),"TX setup reused an unreleased ring");
    boundary.tx_memory.assign(slots,std::vector<uint8_t>(bytes));
    boundary.tx_cancel_settled=false;
    ++boundary.tx_generation;
    return 0;
}
extern "C" void* fpga_tx_ring_buffer(fpga_t*,unsigned slot) {return boundary.tx_memory.at(slot).data();}
extern "C" int fpga_tx_ring_submit(fpga_t*,unsigned slot,unsigned words) {
    for(const auto& entry:boundary.tx_pending)check(entry.first!=slot,"TX slot resubmitted while DMA owned");
    boundary.tx_pending.push_back({slot,words});return 0;
}
extern "C" int fpga_tx_ring_reap(fpga_t* f,fpga_rx_ring_req* r,unsigned timeout) {
    check(!boundary.tx_pending.empty(),"TX reap without submit");
    const auto req=boundary.tx_pending.front();boundary.tx_pending.pop_front();
    if (boundary.tx_cancel_settled) {
        boundary.tx_cleanup_trace.push_back(101);
        *r={};r->slot=req.first;r->error=-ECANCELED;
        if (boundary.tx_cancel_terminal) boundary.tx_cancel_terminal(*r);
        return 0;
    }
    std::memcpy(boundary.tx_mapped.data(),boundary.tx_memory.at(req.first).data(),req.second*4);
    const auto result=fpga_dma_ch_mapped(f,1,3,req.second,timeout);
    if(result<0)return -1;
    *r={};r->slot=req.first;r->length_dw=result;return 0;
}
extern "C" int fpga_tx_ring_close(fpga_t*) {
    if (boundary.tx_cancel_enabled) boundary.tx_cleanup_trace.push_back(102);
    check(boundary.tx_pending.empty(),"TX queue closed before DMA completion");boundary.tx_memory.clear();return 0;
}

#ifdef IQTAXI_HAS_U230_CANCEL
extern "C" int fpga_ring_cancel_query(fpga_t*,unsigned direction,fpga_ring_cancel_req* r) {
#ifdef IQTAXI_HAS_U230_RX_RECOVERY
    if (direction==0 && !boundary.ring_pending.empty()) {*r={};r->generation=17;return 0;}
#endif
    if (!boundary.tx_cancel_enabled) {errno=ENOTTY;return -1;}
    check(direction==1,"unexpected ring query");
    *r={};r->generation=boundary.tx_generation;return 0;
}
extern "C" int fpga_ring_cancel_all(fpga_t*,unsigned direction,unsigned generation,unsigned timeout,
                                    fpga_ring_cancel_req* r) {
#ifdef IQTAXI_HAS_U230_RX_RECOVERY
    if (direction==0) {
        check(generation==17 && timeout>0,"invalid RX settlement generation");
        ++boundary.rx_cancel_calls;
        if (boundary.rx_cancel_timeouts) {--boundary.rx_cancel_timeouts;errno=ETIMEDOUT;return -1;}
        boundary.ring_pending.clear();
        *r={};r->generation=generation;r->settled=1;r->status=8;return 0;
    }
#endif
    check(direction==1 && generation==boundary.tx_generation && timeout>0,"invalid settlement request");
    boundary.tx_cleanup_trace.push_back(100);
    if (boundary.tx_cancel_timeouts) {
        --boundary.tx_cancel_timeouts;
        errno=ETIMEDOUT;
        return -1;
    }
    boundary.tx_cancel_settled=true;
    *r={};r->generation=generation;r->settled=1;r->status=8;return 0;
}
#endif
