#include "u230_capture_metadata.hpp"
#include "sdr/api/U230ControlDevice.hpp"
#include "../../driver/U230/u230_iq_protocol.hpp"
#include "../../driver/U230/u230_channel_mode.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <fstream>
#include <iostream>
#include <thread>
#include <vector>

namespace {
uint64_t integer(const std::string& text,uint64_t low,uint64_t high) {
    size_t used=0;
    if(text.empty() || text[0]=='-')throw std::invalid_argument("invalid unsigned value: "+text);
    const auto value=std::stoull(text,&used,0);
    if(used!=text.size() || value<low || value>high)throw std::invalid_argument("option out of range: "+text);
    return value;
}
struct TxMute {
    sdr::api::U230ControlDevice& device;
    ~TxMute() {
        try {device.muteRfTx();}
        catch(const std::exception& e) {std::cerr<<"RF_MUTE_FAILED "<<e.what()<<'\n';}
    }
};
struct RxStats {
    uint32_t mask=3;
    std::array<double,2> power{};
    std::array<uint64_t,2> clips{};
    uint64_t samples=0,first_tick=0,last_tick=0;
    void consume(const uint8_t* bytes,size_t size) {
        // Inspect a bounded subset for amplitude. receiveRxStream validates every
        // packet's length, sequence and timestamp independently of this callback.
        for(size_t at=0;at<size;at+=4096) {
            const auto header=sdr::driver::u230::decode_iq_header(bytes+at,4096,false);
            if(samples==0)first_tick=header.timestamp;
            const unsigned channels=sdr::driver::u230::channel_count(mask);
            const unsigned step=unsigned(sdr::driver::u230::ticks_per_packet(mask));
            last_tick=header.timestamp+step-1;
            for(unsigned n=0;n<step;n+=16) {
                for(unsigned lane=0;lane<channels;++lane) {
                    const unsigned c=sdr::driver::u230::physical_channel(mask,lane);
                    int16_t i=0,q=0;
                    sdr::driver::u230::decode_sc16(bytes+at+16+n*channels*4+lane*4,false,i,q);
                    power[c]+=double(i)*i+double(q)*q;
                    if(i>=2047 || i<=-2048 || q>=2047 || q<=-2048)++clips[c];
                }
                ++samples;
            }
        }
    }
};
}
int main(int argc,char** argv) {
    try {
        bool run=false,have_rx_lo=false,have_tx_lo=false;
        std::string mode="rx",output;
        sdr::api::U230Ad9361Options init;
        sdr::api::U230RfStreamOptions rf;
        uint32_t packets=4096,amplitude=2048,mask=3;
        for(int n=1;n<argc;++n) {
            const std::string arg=argv[n];
            if(arg=="--help") {
                std::cout<<"u230_rf_stream --run --mode rx|tx|duplex --rx-lo Hz [--tx-lo Hz]\n"
                    "  [--rate Hz] [--bandwidth Hz] [--rx-port 0..2] [--tx-port 0..1]\n"
                    "  [--rx-gain dB] [--tx-attenuation-mdb N] [--amplitude 1..8192]\n"
                    "  [--packets N] [--mask 1|2|3] [--output FILE]\n"
                    "Initializes AD9361 with PN validation, then disables BIST/digital loopback.\n"
                    "Physical 2R2T; paired mask=1 RX1/TX1, 2 RX2/TX2, 3 both. Tones Fs/64 and Fs/32.\n"
                    "RX output includes FILE.meta.json and IQTAXI headers; RX values are signed 12-bit in 16-bit words.\n"
                    "Reports transport completion and sampled RMS, not an RF quality pass.\n";
                return 0;
            }
            if(arg=="--run"){run=true;continue;}
            if(n+1==argc)throw std::invalid_argument("missing value for "+arg);
            const std::string value=argv[++n];
            if(arg=="--mode")mode=value;
            else if(arg=="--mask")mask=integer(value,1,3);
            else if(arg=="--rx-lo"){init.rx_lo_hz=integer(value,70000000,6000000000ULL);have_rx_lo=true;}
            else if(arg=="--tx-lo"){init.tx_lo_hz=integer(value,47000000,6000000000ULL);have_tx_lo=true;}
            else if(arg=="--rate")init.sample_rate_hz=integer(value,2083334,61440000);
            else if(arg=="--bandwidth")init.bandwidth_hz=integer(value,200000,56000000);
            else if(arg=="--rx-port")rf.rx_port=integer(value,0,2);
            else if(arg=="--tx-port")rf.tx_port=integer(value,0,1);
            else if(arg=="--rx-gain"){
                size_t used=0;auto gain=std::stol(value,&used);
                if(used!=value.size() || gain<-3 || gain>77)throw std::invalid_argument("RX gain outside -3..77 dB");
                rf.rx_gain_db={int32_t(gain),int32_t(gain)};
            }
            else if(arg=="--tx-attenuation-mdb"){
                const auto att=integer(value,0,89750);
                if(att%250)throw std::invalid_argument("TX attenuation must use 250 mdB steps");
                rf.tx_attenuation_mdB={uint32_t(att),uint32_t(att)};
            }
            else if(arg=="--packets")packets=integer(value,1,UINT32_MAX-60000);
            else if(arg=="--amplitude")amplitude=integer(value,1,8192);
            else if(arg=="--output")output=value;
            else throw std::invalid_argument("unknown argument: "+arg);
        }
        if(!run)throw std::invalid_argument("--run required");
        if(mode!="rx" && mode!="tx" && mode!="duplex")throw std::invalid_argument("mode must be rx, tx or duplex");
        const bool receive=mode!="tx",transmit=mode!="rx";
        if(!have_rx_lo || (transmit && !have_tx_lo))throw std::invalid_argument("explicit --rx-lo required; TX also requires --tx-lo");
        if(!transmit)init.tx_lo_hz=init.rx_lo_hz;
        if(!receive && !output.empty())throw std::invalid_argument("--output requires RX");
        // Open output before touching hardware; disk throughput is the caller's responsibility.
        std::ofstream file;
        if(!output.empty()) {file.open(output,std::ios::binary);if(!file)throw std::runtime_error("cannot open RX output");}
        sdr::api::U230ControlDevice device;
        std::cout<<std::unitbuf<<"RF_STREAM BUILD_ID="<<std::hex<<device.info().build_id<<std::dec<<" mask="<<mask<<" physical_pair="<<(mask==3?"RX1+RX2/TX1+TX2":mask==2?"RX2/TX2":"RX1/TX1")<<'\n';
        if(!output.empty()) {
            std::ofstream metadata(output+".meta.json");
            sdr::example::write_rx_capture_metadata(metadata,mask,init.sample_rate_hz,device.info().build_id);
        }
        device.initializeAd9361(init);
        TxMute mute{device};
        rf.tx_enable=transmit;
        const auto configured=device.configureRfStream(rf);
        std::cout<<"RF_CONFIG rx_lo="<<configured.rx_lo_hz<<" tx_lo="<<configured.tx_lo_hz
            <<" rx_port="<<configured.rx_port<<" tx_port="<<configured.tx_port
            <<" rx_gain_db="<<configured.rx_gain_db[0]<<','<<configured.rx_gain_db[1]
            <<" tx_attenuation_mdb="<<configured.tx_attenuation_mdB[0]<<','<<configured.tx_attenuation_mdB[1]
            <<" tone_hz="<<init.sample_rate_hz/64.0<<','<<init.sample_rate_hz/32.0<<'\n';
        const unsigned channels=sdr::driver::u230::channel_count(mask), stride=channels*4;
        std::vector<uint8_t> waveform(64*stride);
        constexpr double pi=3.14159265358979323846;
        for(unsigned n=0;n<64;++n)for(unsigned lane=0;lane<channels;++lane) {
            const unsigned c=sdr::driver::u230::physical_channel(mask,lane);
            const double angle=2*pi*n*(c+1)/64;
            sdr::driver::u230::encode_sc16(waveform.data()+n*stride+lane*4,true,
                int16_t(std::lround(amplitude*std::cos(angle))),int16_t(std::lround(amplitude*std::sin(angle))));
        }
        auto producer=[&](uint8_t* dest,size_t bytes,uint64_t first) {
            size_t pos=(first%64)*stride;
            while(bytes) {
                const auto count=std::min(bytes,waveform.size()-pos);
                std::memcpy(dest,waveform.data()+pos,count);
                dest+=count;bytes-=count;pos=0;
            }
        };
        RxStats stats;stats.mask=mask;
        auto consumer=[&](const uint8_t* bytes,size_t size) {
            stats.consume(bytes,size);
            if(file.is_open()) {
                file.write(reinterpret_cast<const char*>(bytes),size);
                if(!file)throw std::runtime_error("RX output write failed");
            }
        };
        sdr::api::U230RxStreamOptions rx;
        rx.channel_mask=mask;rx.sample_rate_hz=init.sample_rate_hz;
        rx.packet_count=packets+(transmit ? 60000 : 0);
        sdr::api::U230TxStreamOptions tx;
        tx.channel_mask=mask;tx.sample_rate_hz=init.sample_rate_hz;tx.packet_count=packets;
        tx.lead_ticks=init.sample_rate_hz/5;
        sdr::api::U230RxStreamReport rx_report;
        sdr::api::U230TxStreamReport tx_report;
        std::exception_ptr rx_error,tx_error;
        std::thread reader;
        if(receive)reader=std::thread([&] {
            try {rx_report=device.receiveRxStream(rx,consumer);}catch(...){rx_error=std::current_exception();}
        });
        try {
            if(transmit && receive) {
                const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(2);
                while(((device.readAxi32(0x44a20008)>>4)&15)!=2) {
                    if(std::chrono::steady_clock::now()>deadline)throw std::runtime_error("RX start timeout");
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            if(transmit)tx_report=device.transmitTxStream(tx,producer);
        }catch(...){tx_error=std::current_exception();}
        if(reader.joinable())reader.join();
        if(tx_error)std::rethrow_exception(tx_error);
        if(rx_error)std::rethrow_exception(rx_error);
        device.muteRfTx();
        std::cout<<"RF_TRANSPORT_COMPLETE rx_packets="<<rx_report.packets<<" tx_packets="<<tx_report.packets
            <<" rx_dma="<<rx_report.dma_count<<" tx_dma="<<tx_report.dma_count
            <<" first_rx_tick="<<stats.first_tick<<" last_rx_tick="<<stats.last_tick;
        if(stats.samples)for(unsigned lane=0;lane<channels;++lane) {
            const unsigned c=sdr::driver::u230::physical_channel(mask,lane);
            std::cout<<" rx"<<(c+1)<<"_rms="<<std::sqrt(stats.power[c]/stats.samples)
                <<" rx"<<(c+1)<<"_sampled_clips="<<stats.clips[c];
        }
        std::cout<<" rf_quality=not_evaluated\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL_RF_STREAM "<<e.what()<<'\n';return 1;}
}
