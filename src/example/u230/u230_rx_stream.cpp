#include "sdr/api/U230ControlDevice.hpp"
#include "../../driver/U230/u230_iq_protocol.hpp"
#include <atomic>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <thread>

namespace {
uint32_t number(const std::string& text)
{
    size_t end = 0;
    const auto value = std::stoull(text,&end,0);
    if (end != text.size() || value > UINT32_MAX) throw std::invalid_argument("invalid number: "+text);
    return uint32_t(value);
}
uint16_t reverse12(uint16_t value)
{
    value = uint16_t(((value & 0x5555) << 1) | ((value >> 1) & 0x5555));
    value = uint16_t(((value & 0x3333) << 2) | ((value >> 2) & 0x3333));
    value = uint16_t(((value & 0x0f0f) << 4) | ((value >> 4) & 0x0f0f));
    return uint16_t((value << 8) | (value >> 8)) >> 4;
}
struct RegisterRestore {
    sdr::api::U230ControlDevice& device;
    bool active = false;
    uint8_t bist = 0;
    uint32_t adc[4]{};
    void restore()
    {
        if (!active) return;
        device.writeSpi8(0x3f4,bist);
        for (unsigned c=0;c<4;++c) device.writeAxi32(0x44a00400+c*0x40,adc[c]);
        active = false;
    }
    ~RegisterRestore()
    {
        try { restore(); }
        catch (const std::exception& error) { std::cerr << "RESTORE_FAILED " << error.what() << '\n'; }
    }
};
}

int main(int argc,char** argv)
{
    try {
        sdr::api::U230RxStreamOptions options;
        bool run = false, initialize = true, prbs = false, control = false;
        std::string output;
        for (int i=1;i<argc;++i) {
            const std::string arg = argv[i];
            if (arg == "--help") {
                std::cout << "u230_rx_stream --run [--skip-init] [--prbs] [--control] "
                             "[--packets N] [--dma-packets N] [--queue-depth N] [--mask 1|3] [--rate Hz] [--output FILE]\n"
                             "One uninterrupted acquisition across repeated ch1 SG DMA; FPGA CSR ABI v2 required.\n";
                return 0;
            }
            if (arg == "--run") run = true;
            else if (arg == "--skip-init") initialize = false;
            else if (arg == "--prbs") prbs = true;
            else if (arg == "--control") control = true;
            else if (i+1 < argc && arg == "--packets") options.packet_count = number(argv[++i]);
            else if (i+1 < argc && arg == "--dma-packets") options.packets_per_dma = number(argv[++i]);
            else if (i+1 < argc && arg == "--queue-depth") options.queue_depth = number(argv[++i]);
            else if (i+1 < argc && arg == "--mask") options.channel_mask = number(argv[++i]);
            else if (i+1 < argc && arg == "--rate") options.sample_rate_hz = number(argv[++i]);
            else if (i+1 < argc && arg == "--output") output = argv[++i];
            else throw std::invalid_argument("unknown argument: "+arg);
        }
        if (!run) throw std::invalid_argument("--run required");
        const unsigned channels = options.channel_mask == 3 ? 2 : 1;
        sdr::api::U230ControlDevice device;
        std::cout << std::unitbuf << "U230 continuous RX BUILD_ID=" << std::hex << device.info().build_id << std::dec
                  << " mask=" << options.channel_mask << " packets=" << options.packet_count
                  << " dma_packets=" << options.packets_per_dma << '\n';
        if (initialize) {
            sdr::api::U230Ad9361Options rf;
            rf.sample_rate_hz = options.sample_rate_hz;
            const auto result = device.initializeAd9361(rf);
            std::cout << "PASS_INIT_PN 2R2T RX=" << result.sample_rate_hz << " TX=" << result.tx_sample_rate_hz << '\n';
        }
        RegisterRestore restore{device};
        if (prbs) {
            restore.bist = device.readSpi8(0x3f4);
            for (unsigned c=0;c<4;++c) restore.adc[c] = device.readAxi32(0x44a00400+c*0x40);
            restore.active = true;
            for (unsigned c=0;c<4;++c) device.writeAxi32(0x44a00400+c*0x40,0x51);
            device.writeSpi8(0x3f4,9);
        }
        std::ofstream file;
        if (!output.empty()) {
            file.open(output,std::ios::binary);
            if (!file) throw std::runtime_error("cannot open output file");
        }
        uint16_t previous[2]{};
        bool have_previous[2]{};
        uint64_t transitions[2]{}, checked = 0;
        std::atomic<bool> stop_control{false};
        std::exception_ptr control_error;
        uint64_t control_reads = 0;
        std::thread reader;
        if (control) reader = std::thread([&] {
            try {
                while (!stop_control.load()) {
                    if (device.peek(0) != 0x30333255) throw std::runtime_error("control identity changed");
                    (void)device.readAxi32(0x44a20008);
                    ++control_reads;
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            } catch (...) { control_error = std::current_exception(); }
        });
        const auto stop_reader = [&] { stop_control = true; if (reader.joinable()) reader.join(); };
        const auto begin = std::chrono::steady_clock::now();
        sdr::api::U230RxStreamReport report;
        try {
            report = device.receiveRxStream(options,[&](const uint8_t* bytes,size_t size) {
                if (file.is_open()) {
                    file.write(reinterpret_cast<const char*>(bytes),size);
                    if (!file) throw std::runtime_error("output write failed");
                }
                if (!prbs) return;
                for (size_t offset=0;offset<size;offset+=4096) {
                    for (size_t word=16;word<4096;word+=4) {
                        const unsigned channel = ((word-16)/4)%channels;
                        const auto i = uint16_t(sdr::driver::u230::iq_load_le(bytes+offset+word,2)) & 0xfff;
                        const auto q = uint16_t(sdr::driver::u230::iq_load_le(bytes+offset+word+2,2)) & 0xfff;
                        const auto reverse = reverse12(q);
                        const auto pn = uint16_t((i << 4) | (reverse & 15));
                        if ((i & 255) != (reverse >> 4) || pn == 0)
                            throw std::runtime_error("PRBS I/Q relation failure at word "+std::to_string(checked));
                        if (have_previous[channel]) {
                            const auto expected = uint16_t((previous[channel] << 1) | __builtin_parity(previous[channel] & 0xfff6u));
                            if (pn != expected) throw std::runtime_error("PRBS discontinuity channel="+std::to_string(channel)+" word="+std::to_string(checked));
                            ++transitions[channel];
                        }
                        previous[channel] = pn;
                        have_previous[channel] = true;
                        ++checked;
                    }
                }
            });
        } catch (...) {
            stop_reader();
            try {
                std::cerr << "FPGA_DIAG state=0x" << std::hex << device.readAxi32(0x44a20008)
                          << " error=" << device.readAxi32(0x44a2000c)
                          << " pending=" << device.readAxi32(0x44a20064)
                          << " first_error_tick=" << device.readAxi32(0x44a20070) << ':' << device.readAxi32(0x44a2006c)
                          << std::dec << '\n';
            } catch (...) {}
            throw;
        }
        stop_reader();
        if (control_error) std::rethrow_exception(control_error);
        const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();
        restore.restore();
        std::cout << "PASS_RX_STREAM packets=" << report.packets << " samples_per_channel=" << report.samples_per_channel
                  << " bytes=" << report.bytes << " dma_count=" << report.dma_count
                  << " first_tick=" << report.first_tick << " last_tick=" << report.last_tick
                  << " pn0=" << transitions[0] << " pn1=" << transitions[1] << " control_reads=" << control_reads
                  << " max_reissue_gap_ns=" << report.max_reissue_gap_ns << " max_copy_ns=" << report.max_copy_ns
                  << " software_hwm=" << report.software_queue_high_water << " fpga_hwm=" << report.fpga_queue_high_water
                  << " elapsed_s=" << elapsed << " wire_MBps=" << report.bytes/elapsed/1e6 << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL_RX_STREAM " << error.what() << '\n';
        return 1;
    }
}
