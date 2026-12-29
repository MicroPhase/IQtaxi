// Check actual hardware time and continued reception in a single UHD session.
// No TX waveform: muted by default, with an optional internal digital loopback.
#include <uhd/usrp/multi_usrp.hpp>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using Radio = uhd::usrp::multi_usrp;
using Clock = std::chrono::steady_clock;
using Sample = std::complex<int16_t>;

static void receive(const Radio::sptr& radio, const uhd::rx_streamer::sptr& stream,
                    int64_t rate, bool changed)
{
    std::vector<Sample> samples(64*1020);
    int64_t count=0, first=0;
    unsigned boundaries=0;
    auto host_start=Clock::now();
    auto device_start=radio->get_time_now();
    while (count<rate/4) {
        uhd::rx_metadata_t md;
        const auto n=stream->recv(samples.data(),samples.size(),md,1.0);
        if (!n && changed && !count && !boundaries && md.error_code==uhd::rx_metadata_t::ERROR_CODE_OVERFLOW) {
            ++boundaries;
            continue;
        }
        if (!n || md.error_code!=uhd::rx_metadata_t::ERROR_CODE_NONE || !md.has_time_spec)
            throw std::runtime_error("R1 RX failed at "+std::to_string(count)+": "+md.strerror());
        const auto tick=md.time_spec.to_ticks(rate);
        if (!count) first=tick;
        if (tick!=first+count) throw std::runtime_error("R1 RX timestamp jump");
        count+=n;
    }
    const auto device_end=radio->get_time_now();
    const auto host_end=Clock::now();
    const auto seconds=std::chrono::duration<double>(host_end-host_start).count();
    const auto ratio=(device_end-device_start).get_real_secs()/seconds;
    std::cout<<"R1_RATE_VERIFY hz="<<rate<<" first="<<first<<" count="<<count
             <<" boundaries="<<boundaries<<" device_host_ratio="<<ratio<<std::endl;
    if (boundaries!=unsigned(changed) || !(ratio>0.98 && ratio<1.02))
        throw std::runtime_error("wrong segment boundary or sample clock");
}

int main(int argc, char** argv) try {
    if (argc<3) throw std::invalid_argument("usage: u230_r1_rate_sweep muted|r1_loopback hz [hz ...]");
    const std::string mode=argv[1];
    if (mode!="muted" && mode!="r1_loopback") throw std::invalid_argument("unsupported test route");
    std::vector<int64_t> rates;
    for (int i=2;i<argc;++i) {
        auto rate=std::stoll(argv[i]);
        if (rate<2084000 || rate>122880000 || rate%1000 || std::to_string(rate)!=argv[i])
            throw std::invalid_argument("invalid R1 rate");
        rates.push_back(rate);
    }
    auto radio=Radio::make("type=u230,addr=0,tx_mode="+mode+
                           ",master_clock_rate="+std::to_string(rates.front()));
    const auto range=radio->get_rx_rates();
    if (radio->get_rx_num_channels()!=1 || range.start()!=2084000 ||
        range.stop()!=122880000 || range.step()!=1000)
        throw std::runtime_error("unexpected R1 rate range");
    radio->set_rx_gain(30);
    const auto lo=radio->get_rx_freq(), bw=radio->get_rx_bandwidth();
    auto stream=radio->get_rx_stream(uhd::stream_args_t("sc16","sc16"));
    uhd::stream_cmd_t start(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
    start.stream_now=true;
    stream->issue_stream_cmd(start);
    const uhd::stream_cmd_t stop(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS);
    try {
        for (size_t i=0;i<rates.size();++i) {
            const auto hz=rates[i];
            auto before=Clock::now();
            if (i%3==1) radio->set_rx_rate(hz);
            if (i%3==2) radio->set_tx_rate(hz);
            if (i%3==0) radio->set_master_clock_rate(hz);
            auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-before).count();
            std::cout<<"R1_RATE_APPLY hz="<<hz<<" elapsed_ms="<<ms<<std::endl;
            if (radio->get_rx_rate()!=hz || radio->get_tx_rate()!=hz ||
                radio->get_master_clock_rate()!=hz || radio->get_rx_gain()!=30 ||
                radio->get_rx_freq()!=lo || radio->get_rx_bandwidth()!=bw)
                throw std::runtime_error("R1 shared clock or RF setting mismatch");
            receive(radio,stream,hz,i && rates[i-1]!=hz);
        }
    } catch (...) {
        try {stream->issue_stream_cmd(stop);} catch(const std::exception& e) {
            std::cerr<<"RX_STOP_FAILED "<<e.what()<<std::endl;
        }
        throw;
    }
    stream->issue_stream_cmd(stop);
    std::cout<<"PASS_R1_RATE_SWEEP checks="<<rates.size()<<std::endl;
    return 0;
} catch(const std::exception& e) {
    std::cerr<<"R1_RATE_FAILED "<<e.what()<<std::endl;
    return 1;
}
