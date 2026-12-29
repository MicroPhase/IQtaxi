#include <uhd/usrp/multi_usrp.hpp>
#include <complex>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <vector>
#include <cmath>
#include <algorithm>
#include <chrono>
#include <thread>
int main(int argc, char** argv) try {
    const bool recover=argc==5 && std::string(argv[4])=="--rx-recover";
    if(argc!=4 && argc!=5) throw std::runtime_error("usage: capture <Hz> <gain dB> <file.sc16> [--rx-recover|rate_hz]");
    if(std::ifstream(argv[3])) throw std::runtime_error("output already exists");
    const long long rate=(argc==5 && !recover) ? std::stoll(argv[4]) : 122880000;
    if(rate<2084000 || rate>122880000 || rate%1000)
        throw std::invalid_argument("rate must be 2084000..122880000 in 1000 Hz steps");
    const double center=std::stod(argv[1]), gain=std::stod(argv[2]);
    auto r=uhd::usrp::multi_usrp::make("type=u230,addr=0,tx_mode=muted,u230_bandwidth_hz=56000000,master_clock_rate="+std::to_string(rate));
    std::cout<<"CHANNELS rx="<<r->get_rx_num_channels()<<" tx="<<r->get_tx_num_channels()<<std::endl;
    if(r->get_rx_num_channels()!=1) throw std::runtime_error("expected RX1 only");
    bool blocked=false;
    try {r->get_tx_stream(uhd::stream_args_t("sc16","sc16"));}
    catch(const std::exception& e) {blocked=std::string(e.what()).find("RX-only")!=std::string::npos;}
    if(!blocked) throw std::runtime_error("expected TX disabled");
    std::cout<<"TX_DISABLED"<<std::endl;
    const auto rates=r->get_rx_rates();
    if(rates.start()!=2084000 || rates.stop()!=122880000 || rates.step()!=1000) throw std::runtime_error("unexpected RX rate range");
    r->set_rx_rate(rate);
    r->set_rx_freq(center);
    r->set_rx_gain(gain);
    auto freq=r->get_rx_freq(), bw=r->get_rx_bandwidth(), actual_gain=r->get_rx_gain();
    std::cout<<std::fixed<<std::setprecision(1)<<"CONFIG rate="<<r->get_rx_rate()<<" center="<<freq<<" bw="<<bw<<" gain="<<actual_gain<<std::endl;
    if(std::abs(freq-center)>5 || bw!=56000000 || gain!=actual_gain || r->get_rx_rate()!=rate)
        throw std::runtime_error("RF readback mismatch");
    auto rx=r->get_rx_stream(uhd::stream_args_t("sc16","sc16"));
    using C=std::complex<int16_t>;
    constexpr size_t N=1<<23;
    std::vector<C> x(N), scratch(65536);
    r->set_time_now(uhd::time_spec_t(0.0));
    uhd::stream_cmd_t cmd(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
    cmd.stream_now=false;
    long long t0=rate/4;
    cmd.time_spec=uhd::time_spec_t::from_ticks(t0,rate);
    rx->issue_stream_cmd(cmd);
    size_t n=0,calls=0;
    long long skipped=0;
    size_t pauses=0, gaps=0, last_resume=0;
    bool notified=false;
    std::exception_ptr failure;
    try {
        while(n<size_t(rate)) {
            // Keep the saved spectrum contiguous. Starve only the application
            // reader; the hardware capture and DMA worker stay running.
            if(recover && pauses<2 && n>=size_t(rate)/4*(pauses+1)) {
                ++pauses;
                std::this_thread::sleep_for(std::chrono::milliseconds(180));
            }
            uhd::rx_metadata_t md;
            const auto take=std::min(scratch.size(), (n<N?N:size_t(rate))-n);
            auto m=rx->recv(n<N?x.data()+n:scratch.data(),take,md,2.0,false);
            if(recover && !m && md.error_code==uhd::rx_metadata_t::ERROR_CODE_OVERFLOW &&
               n>=N && !notified) {
                notified=true;
                continue;
            }
            if(notified && m && md.has_time_spec) {
                const auto missing=md.time_spec.to_ticks(rate)-t0-static_cast<long long>(n)-skipped;
                if(missing<=0 || missing%1020) throw std::runtime_error("invalid post-overflow timestamp");
                skipped+=missing;
                last_resume=n;
                ++gaps;
                notified=false;
                std::cout<<"R1_RX_RESUME lost="<<missing<<" tick="<<md.time_spec.to_ticks(rate)<<std::endl;
            }
            if(!m || md.error_code!=uhd::rx_metadata_t::ERROR_CODE_NONE || !md.has_time_spec ||
                md.time_spec.to_ticks(rate)!=t0+static_cast<long long>(n)+skipped)
                throw std::runtime_error("RX discontinuity at n="+std::to_string(n)+" tick="+std::to_string(md.time_spec.to_ticks(rate))+" "+md.strerror());
            n+=m; ++calls;
        }
    } catch(...) { failure=std::current_exception(); }
    if(failure) try {std::rethrow_exception(failure);}catch(const std::exception &e){std::cerr<<"FIRST_ERROR "<<e.what()<<std::endl;}
    rx->issue_stream_cmd(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS);
    if(failure) std::rethrow_exception(failure);
    if(recover && (gaps<2 || n-last_resume<size_t(rate)/8))
        throw std::runtime_error("RX did not sustain capture after both injected overflows");
    std::ofstream out(argv[3],std::ios::binary);
    out.write(reinterpret_cast<const char*>(x.data()),x.size()*sizeof(C));
    out.close();
    if(!out) throw std::runtime_error("write failed");
    // Headers are removed by IQTAXI. Starting at the first sample of the
    // first packet keeps the 255 x 128-bit payload positions aligned.
    // Reduce activity across packets, never across different beat positions.
    std::array<uint32_t,1020> high{},low{};
    for(size_t i=0;i<N;++i) {
        const auto word=uint32_t(uint16_t(x[i].real())) | (uint32_t(uint16_t(x[i].imag()))<<16);
        high[i%1020] |= word;
        low[i%1020] |= ~word;
    }
    size_t suspect=0;
    for(size_t b=0;b<255;++b) {
        uint32_t activity=0xffffffff;
        for(size_t j=4*b;j<4*b+4;++j) activity &= high[j]&low[j];
        if (activity!=0xffffffff) ++suspect;
    }
    std::cout<<"RX_ACTIVITY suspect_beats="<<suspect<<"/255"<<std::endl;
    if(suspect) throw std::runtime_error("constant bits by packet position; check input level and FPGA payload");
    if(recover) std::cout<<"R1_RX_RECOVERED gaps="<<gaps<<" lost="<<skipped<<" after="<<n-last_resume<<std::endl;
    std::cout<<"PASS_UHD_RX samples="<<n<<" first="<<t0<<" last="<<t0+n+skipped-1<<" calls="<<calls<<" saved="<<N<<std::endl;
    return 0;
} catch(const std::exception& e){std::cerr<<"CAPTURE_FAILED "<<e.what()<<std::endl;return 1;}
