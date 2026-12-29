// Hardware-only, explicitly muted. No automatic CTest registration.
#include <sdr/api/DeviceCapabilities.hpp>
#include <sdr/api/U230RxStreamer.hpp>
#include <sdr/api/U230TxStreamer.hpp>
#include "../src/driver/U230/u230_latency.hpp"
#include <atomic>
#include <charconv>
#include <complex>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifdef __linux__
#include <sys/mman.h>
#endif

using namespace sdr::api;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using sdr::driver::u230::SessionMetric;
constexpr uint64_t padded_samples(uint64_t frames, unsigned channels, uint64_t frame=3840) {
    const uint64_t step=1020/channels;
    return ((frames*frame+step-1)/step)*step;
}
static_assert(padded_samples(35000,1)==134400300);
static_assert(padded_samples(1800000,2)>=6912000000ULL);
static_assert(padded_samples(1800000,2)<6912000510ULL);
static_assert(1118482ULL*3840>UINT32_MAX && 1118481ULL*3840<UINT32_MAX);
static_assert(padded_samples(1800000,1,7680)==13824000840ULL);
static_assert(padded_samples(1800000,1,30720)==55296000300ULL);

struct Profile {
    uint32_t rate, bandwidth;
};

// Preserve the original 15/25 CLI. 6 PRB uses a 2x resampled RF stream.
static Profile lte_profile(const std::string& prb, const std::string& fft)
{
    const bool standard = fft == "standard";
    if (!standard && fft != "short") throw std::invalid_argument("expected standard or short FFT");
    if (prb == "6" && !standard) return {3840000, 1400000};
    if (prb == "15") return {3840000, 3000000};
    if (prb == "25") return {standard ? 7680000u : 5760000u, 5000000};
    if (prb == "50") return {standard ? 15360000u : 11520000u, 10000000};
    if (prb == "75") return {standard ? 23040000u : 15360000u, 15000000};
    if (prb == "100") return {standard ? 30720000u : 23040000u, 20000000};
    throw std::invalid_argument("unsupported LTE PRB/FFT combination");
}

int main(int argc, char** argv) try {
    if (argc<2 || argc>6 || std::string(argv[1])!="--muted")
        throw std::invalid_argument("usage: --muted [seconds [reactive|timed1|timed2|untimed2|rx|tx [6|15|25|50|75|100 [short|standard]]]]");
    uint64_t seconds=35;
    if (argc>=3) {
        const auto end=argv[2]+std::strlen(argv[2]);
        const auto parsed=std::from_chars(argv[2],end,seconds);
        if (parsed.ec!=std::errc{} || parsed.ptr!=end || !seconds || seconds>7200)
            throw std::invalid_argument("expected 1..7200 seconds");
    }
    const std::string mode=argc>=4?argv[3]:"reactive";
    const bool reactive=mode=="reactive", timed=mode!="untimed2";
    const bool rx_only=mode=="rx", tx_only=mode=="tx";
    if (!rx_only && !tx_only && !reactive && timed && mode!="timed1" && mode!="timed2")
        throw std::invalid_argument("unknown mode");
    const unsigned channels=(mode=="timed2" || !timed)?2:1;
    const std::string prb=argc>=5 ? argv[4] : "15";
    const std::string fft=argc==6 ? argv[5] : (prb=="6" || prb=="15" ? "short" : "standard");
    const auto profile=lte_profile(prb,fft);
    const uint64_t rate=profile.rate, frame=rate/1000, lead=4*frame;
    const uint64_t frames=seconds*1000, padded=padded_samples(frames,channels,frame);
#ifdef __linux__
    if (mlockall(MCL_CURRENT | MCL_FUTURE)) throw std::runtime_error("mlockall failed");
#endif
    auto device=Device::makeDevice("U230_PCIE","0");
    auto* caps=device?queryU230Capabilities(*device):nullptr;
    if (!caps) throw std::runtime_error("U230 not found");
    U230Ad9361Options options;
    options.sample_rate_hz=rate;
    options.bandwidth_hz=profile.bandwidth;
    caps->initializeRf(options);
    const auto rf=caps->getRfConfiguration();
    std::cout<<"U230_RF_RATE rate="<<rf.sample_rate_hz<<" rx_bw="<<rf.rx_bandwidth_hz
             <<" tx_bw="<<rf.tx_bandwidth_hz<<" prb="<<prb<<" fft="<<fft<<std::endl;
    if (rf.tx_enabled || rf.tx_attenuation_mdB[0]!=89750 || rf.tx_attenuation_mdB[1]!=89750 ||
        rf.sample_rate_hz!=rate || rf.rx_bandwidth_hz!=profile.bandwidth ||
        rf.tx_bandwidth_hz!=profile.bandwidth) throw std::runtime_error("RF mute/rate/bandwidth mismatch");
    auto rx=device->get_rx_stream();
    auto tx=device->get_tx_stream();
    auto* reader=queryU230RxStreamer(*rx);
    auto* arm=queryU230RxTimedStart(*rx);
    auto* writer=queryU230TxStreamer(*tx);
    if (!reader || !arm || !writer) throw std::runtime_error("missing timed stream support");
    rx->set_rx_enable_chan(channels==2?3:1);
    rx->set_sample_format(MICRORF_FORMAT_FLOAT32);
    writer->set_channel_mask(channels==2?3:1);
    if (reactive) {
        dynamic_cast<U230RealtimeRx&>(*rx).enable_realtime_rx();
        dynamic_cast<U230RealtimeTx&>(*tx).enable_realtime_tx();
    }
    using IQ=std::complex<float>;
    std::vector<IQ> input[2]={std::vector<IQ>(frame),std::vector<IQ>(frame)};
    std::vector<IQ> tone[2]={std::vector<IQ>(frame),std::vector<IQ>(frame)};
    for (unsigned c=0;c<channels;++c)
        for (unsigned i=0;i<frame;++i)
            tone[c][i]=std::polar(0.125f,float(6.283185307179586*((c+1)*i%64)/64));
    caps->setTimeNow(0);
    const auto clock=caps->getTimeContext();
    if (!clock.rate_valid || clock.sample_rate_hz!=rate || clock.snapshot.armed)
        throw std::runtime_error("invalid sample clock");
    uint64_t first=timed?clock.snapshot.tick+rate/10:0;
    const uint64_t target=first+lead;
    std::atomic<bool> cancel{false};
    std::thread producer;
    std::exception_ptr tx_failure;
    uint64_t received=0, sent=0;
    SessionMetric gaps("rx_frame_gap_us"), response("rx_to_tx_accept_us");
    const auto send_frame=[&](std::vector<IQ>* samples) {
        for (size_t off=0;off<frame;) {
            const void* in[]={samples[0].data()+off,samples[1].data()+off};
            tx_packet_metadata md{};
            md.flags_valid=true;
            md.has_time=timed;
            md.start_of_burst=sent==0;
            md.end_of_burst=sent+frame-off==frames*frame;
            md.timestamp=timed?target+sent:0;
            const auto n=writer->send_for_with_metadata({in,channels},frame-off,MICRORF_FORMAT_FLOAT32,md,500ms);
            if (!n || n>frame-off) throw std::runtime_error("invalid TX count");
            sent+=n; off+=n;
        }
    };
    bool tx_running=false,rx_running=false;
    try {
        if (!tx_only) {
            if (timed) arm->start_at(first); else rx->set_stream_rx_start();
            rx_running=true;
        }
        if (!reactive && !rx_only) {
            if (timed) writer->set_start_tick(target);
            tx->set_stream_tx_start();
            tx_running=true;
            producer=std::thread([&] {
                try {
                    while (!cancel && sent<frames*frame) send_frame(tone);
                } catch (...) {tx_failure=std::current_exception(); cancel=true;}
            });
        }
        auto previous=Clock::now();
        std::optional<uint32_t> epoch;
        for (uint64_t index=0;!tx_only && index<frames && !cancel;++index) {
            for (size_t off=0;off<frame;) {
                U230RxMetadata md;
                int flags=0;
                void* out[]={input[0].data()+off,input[1].data()+off};
                const auto n=reader->recv_with_metadata(out,frame-off,flags,md,500000,false);
                if (!received) {
                    if (!timed) first=md.first_tick;
                    epoch=md.timebase.epoch;
                }
                if (!n || n>frame-off || flags || !md.timebase.rate_valid ||
                    md.sample_rate_hz!=rate || md.first_tick!=first+received || md.timebase.epoch!=epoch)
                    throw std::runtime_error("RX timeout, metadata or timestamp discontinuity");
                off+=n; received+=n;
            }
            const auto now=Clock::now();
            if (index) gaps.observe(std::chrono::duration_cast<std::chrono::microseconds>(now-previous).count());
            previous=now;
            if (reactive) {
                if (!index) {
                    writer->set_start_tick(target);
                    tx->set_stream_tx_start();
                    tx_running=true;
                }
                send_frame(input);
                response.observe(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-now).count());
            }
        }
        if (producer.joinable()) producer.join();
        if (tx_failure) std::rethrow_exception(tx_failure);
        if (tx_running) {
            tx_running=false;
            tx->set_stream_tx_stop();
        }
        if (rx_running) {
            rx_running=false;
            rx->_stop();
        }
    } catch (...) {
        cancel=true;
        if (producer.joinable()) producer.join();
        std::cerr<<"mode="<<mode<<" received="<<received<<" sent="<<sent<<std::endl;
        try {if (tx_running) tx->set_stream_tx_stop();} catch (const std::exception& e) {std::cerr<<e.what()<<std::endl;}
        try {if (rx_running) rx->_stop();} catch (const std::exception& e) {std::cerr<<e.what()<<std::endl;}
        throw;
    }
    if (rx_only) {
        if (received!=frames*frame) throw std::runtime_error("short RX run");
        std::cout<<"PASS_REACTIVE_DUPLEX mode=rx frames="<<frames<<" rx_first="<<first<<" received="<<received<<std::endl;
        return 0;
    }
    const auto report=writer->playback_report();
    if (sent!=frames*frame || (!tx_only && received!=sent) || (timed && report.first_tick!=target) ||
        report.samples_per_channel!=padded || report.last_tick!=report.first_tick+padded-1)
        throw std::runtime_error("FPGA playback mismatch");
    std::cout<<"PASS_REACTIVE_DUPLEX mode="<<mode<<" frames="<<frames<<" rx_first="<<(tx_only?0:first)
        <<" tx_first="<<report.first_tick<<" tx_last="<<report.last_tick
        <<" played="<<report.samples_per_channel<<" received="<<received<<" sent="<<sent
        <<" padding="<<padded-sent<<" rate="<<rate<<" dmas="<<report.dma_count<<std::endl;
    return 0;
} catch (const std::exception& e) {
    std::cerr<<"FAIL_REACTIVE_DUPLEX "<<e.what()<<std::endl;
    return 1;
}
