#include "sdr/api/U230ControlDevice.hpp"
#include <v3pcie.h>
#include "../src/driver/U230/u230_iq_protocol.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <unistd.h>

// Only the external v3pcie boundary is faked. The real implementation TU is linked.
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
    uint32_t caps = 0xf;
    int h2c_result = 8, c2h_result = 8;
    bool h2c_throw = false, c2h_throw = false, overlap_probe = false;
    unsigned c2h_calls = 0, closes = 0, opens = 0, in_flight = 0, max_in_flight = 0;
    int selected_id = -1;
    std::array<uint8_t,131072> mapped{};unsigned iq_calls=0;bool iq_timeout=false;
    unsigned stream_packets=0;
    void reset(uint32_t capabilities = 0xf)
    {
        iq_calls=0;iq_timeout=false;
        requests.clear(); pending.clear(); registers.clear(); alter = {}; caps = capabilities;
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
        throws<sdr::api::U230RemoteError>([&] { device.writeAxi32(0x44a10008, 0x12345678); }, "remote status not classified");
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
void test_stream_dma_fault_ownership()
{
    boundary.reset();Device d(test_id);prepare_stream();boundary.iq_timeout=true;
    sdr::api::U230RxStreamOptions options;options.packet_count=100;options.packets_per_dma=16;
    throws([&]{d.receiveRxStream(options);},"continuous DMA failure accepted");
    const auto calls=boundary.iq_calls;const auto requests=boundary.requests.size();
    throws([&]{d.receiveRxStream(options);},"faulted continuous mapping reused");
    check(boundary.iq_calls==calls && boundary.requests.size()==requests,"faulted stream touched hardware");
    d.peek(0);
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
    if (fpga) { ++boundary.closes; delete fpga; }
}
extern "C" int fpga_bl_h2c_ch(fpga_t* fpga, unsigned channel, unsigned int* data, unsigned count, long long timeout)
{
    std::unique_lock<std::mutex> lock(boundary.mutex);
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
    check(ch==1 && eng==2,"wrong IQ mapping");return boundary.mapped.data();
}
extern "C" int fpga_dma_ch_mapped(fpga_t*,unsigned ch,unsigned eng,unsigned length,long long timeout) {
    check(ch==1 && eng==2 && timeout>0,"wrong IQ DMA ABI");++boundary.iq_calls;
    if(boundary.iq_timeout){errno=ETIMEDOUT;return -1;}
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

int main()
{
    unsigned passed = 0, failed = 0;
    const auto run = [&](const char* name, auto test) {
        try { test(); ++passed; std::cout << "PASS " << name << '\n'; }
        catch (const std::exception& e) { ++failed; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; }
    };
    run("local_and_identity", test_local_and_identity);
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
    run("concurrent_transactions", test_concurrent_transactions);
    std::cout << "U230_PERIPHERAL_CONTROL passed=" << passed << " failed=" << failed << '\n';
    return failed ? 1 : 0;
}
