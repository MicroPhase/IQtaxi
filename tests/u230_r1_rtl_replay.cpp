// Consume the four 20-packet captures from u230_rx_r1_pair_tb +DUMP.
// Use physical byte order; exercise the real decoder with a 3-slot mock ring.
#include "../src/driver/U230/u230_rx_dma_pump.hpp"
#include <deque>
#include <fstream>
#include <iostream>

using namespace sdr::driver::u230;
int main(int argc,char** argv) try {
    if (argc!=2) throw std::invalid_argument("expected RTL dump path");
    std::ifstream input(argv[1], std::ios::binary);
    for (unsigned phase=0; phase<4; ++phase) {
        sdr::api::U230RxStreamOptions opts;
        opts.sample_rate_hz=122880000;
        opts.packet_count=20;
        opts.packets_per_dma=3;
        opts.queue_depth=3;
        opts.timed_start=true;
        uint8_t header[16];
        if (!input.read(reinterpret_cast<char*>(header),16)) throw std::runtime_error("missing RTL header");
        opts.start_tick=decode_iq_header(header,16,false).timestamp;
        input.seekg(-16,std::ios::cur);
        std::vector<std::vector<uint8_t>> ring(3,std::vector<uint8_t>(3*4096));
        std::deque<QueuedRxCompletion> pending;
        unsigned count=0;
        uint16_t first=0;
        auto report=run_rx_queued_pump(opts,
            [&](unsigned s){return ring.at(s).data();},
            [&](unsigned s,unsigned n){pending.push_back({s,n,0});},
            [&]{
                const auto c=pending.front(); pending.pop_front();
                if (!input.read(reinterpret_cast<char*>(ring.at(c.slot).data()),c.bytes))
                    throw std::runtime_error("truncated RTL payload");
                return c;
            }, []{}, [&](const uint8_t* p,size_t bytes){
                for(size_t offset=0;offset<bytes;offset+=4096)
                    for(unsigned k=16;k<4096;k+=4) {
                        int16_t i,q;
                        decode_sc16(p+offset+k,false,i,q);
                        if(!count) first=uint16_t(i);
                        if(uint16_t(i)!=uint16_t(first+count) || uint16_t(q)!=uint16_t(~i))
                            throw std::runtime_error("SC16 ramp mismatch at sample "+std::to_string(count));
                        ++count;
                    }
            }, {}, {}, RxProfile::r1_probe);
        if(count!=20400 || report.samples_per_channel!=count || report.last_tick!=opts.start_tick+count-1 ||
           report.dma_count!=7 || !pending.empty()) throw std::runtime_error("R1 report mismatch");
    }
    if(input.peek()!=std::char_traits<char>::eof()) throw std::runtime_error("unexpected extra RTL data");
    std::cout<<"PASS_U230_R1_RTL_REPLAY packets=80 samples=81600\n";
    return 0;
} catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
