// A finite TX1 burst within a timed RX1 capture. Never select the RF route.
#include <uhd/usrp/multi_usrp.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <complex>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using Sample = std::complex<int16_t>;
constexpr int64_t max_rate = 122880000;
constexpr size_t guard = 16320, chunk = 64*1020;

// Keep one non-packet-aligned PRBS period. Align once and compare the
// complete stream without buffering the whole test or re-syncing after loss.
class Verifier {
    const std::vector<Sample>& ref;
    size_t remaining,offset=0,position=0,zeros=0;
    std::vector<Sample> prefix;
    bool aligned=false, elastic=false, in_gap=false;
public:
    size_t first=0, fill=0, gaps=0, skipped=0;
    Verifier(const std::vector<Sample>& seq, size_t n, bool allow_zero=false)
        :ref(seq),remaining(n),elastic(allow_zero) {
        prefix.reserve(2*guard+32);
    }
    void consume(const Sample* p,size_t len) {
        if (!aligned) {
            const auto take=std::min(len,2*guard+32-prefix.size());
            prefix.insert(prefix.end(),p,p+take);
            p+=take;len-=take;
            if(prefix.size()<2*guard+32) return;
            const auto it=std::search(prefix.begin(),prefix.end(),ref.begin(),ref.begin()+32);
            if(it==prefix.end()) throw std::runtime_error("missing TX signature");
            first=size_t(it-prefix.begin());
            aligned=true;
            consume(prefix.data()+first,prefix.size()-first);
        }
        while(len && remaining) {
            const auto take=std::min({len,ref.size()-offset,remaining});
            auto bad=std::mismatch(p,p+take,ref.data()+offset);
            const auto good=size_t(bad.first-p);
            if(good) {
                if(in_gap && (fill%2)) throw std::runtime_error("partial R1 pair in zero fill");
                in_gap=false;
                position+=good;remaining-=good;p+=good;len-=good;
                offset=(offset+good)%ref.size();
            }
            if(good==take) continue;
            if(!elastic || *p!=Sample{} || position%2)
                throw std::runtime_error("loopback mismatch at TX sample "+std::to_string(position));
            if(!in_gap) ++gaps;
            in_gap=true;
            while(len && *p==Sample{}) { ++p; --len; ++fill; }
            if(fill>2*max_rate) throw std::runtime_error("elastic playback failed to resume");
        }
        if(!std::all_of(p,p+len,[](Sample x){return x==Sample{};}))
            throw std::runtime_error("nonzero DAC padding or tail");
        zeros+=len;
    }
    // Only for a timestamped RX queue overflow inside a known payload
    // region. Do not search for a new signature or skip a TX starvation.
    void skip_rx(size_t count) {
        if(!aligned || in_gap || !count || count%1020 || count>=remaining)
            throw std::runtime_error("invalid RX gap in loopback");
        skipped+=count;
        remaining-=count;
        position+=count;
        offset=(offset+count)%ref.size();
    }
    void finish() const {
        if(!aligned || remaining || zeros<3) throw std::runtime_error("incomplete loopback or padding");
    }
};

int main(int argc, char** argv) try {
    const std::string mode = argc>1 ? argv[1] : "";
    const bool both = mode=="--recover-both";
    const bool recover = mode=="--recover" || both;
    if ((argc!=3 && argc!=4) || (mode!="--muted" && mode!="--loopback" && mode!="--offline" && !recover))
        throw std::invalid_argument("usage: u230_r1_duplex --muted|--loopback|--recover|--recover-both|--offline packets(1..220000000) [rate_hz]");
    const int64_t rate=argc==4 ? std::stoll(argv[3]) : max_rate;
    if (rate<2084000 || rate>max_rate || rate%1000)
        throw std::invalid_argument("R1 rate must be 2084000..122880000 Hz in 1000 Hz steps");
    const int64_t start=rate/4;
    const auto packets = std::stoul(argv[2]);
    if (!packets || packets>220000000 || packets>(SIZE_MAX-2*guard)/1020 ||
        std::to_string(packets)!=argv[2]) throw std::invalid_argument("packet count");
    // Use a non-packet tail to exercise the zero padding and EOB handshake.
    const size_t n = size_t(packets)*1020-3;
    const auto* policy=std::getenv("IQTAXI_U230_TX_CONTINUITY");
    if(recover && (n<size_t(rate)*(both?3:1) || !policy || std::string(policy)!="elastic"))
        throw std::invalid_argument("recovery needs IQTAXI_U230_TX_CONTINUITY=elastic and >=1 s (both: >=3 s)");
    const size_t period=std::min<size_t>(n,1048583);
    std::vector<Sample> data(period), expected(period), received(chunk);
    Verifier verifier(expected,n,recover);
    uint32_t state=0x510af63;
    auto next = [&] {
        state ^= state<<13; state ^= state>>17; state ^= state<<5;
        return int(state&4095)-2048;
    };
    for (size_t k=0;k<period;++k) {
        int i=next();
        const int q=next();
        if(recover && !i && !q) i=1; // reserve complex zero as the gap marker
        data[k]=Sample(i*16,q*16);
        expected[k]=Sample(i,q); // TX [15:4], RX sign-extended [11:0].
    }
    if (mode=="--offline") {
        auto replay=[&](size_t corrupt) {
            Verifier v(expected,n);
            const size_t begin=guard+11;
            for(size_t j=0;j<n+2*guard;j+=chunk) {
                const auto take=std::min(chunk,n+2*guard-j);
                for(size_t k=0;k<take;++k){
                    const auto idx=j+k-begin;
                    received[k]=idx<n?expected[idx%period]:Sample{};
                    if(idx==corrupt)received[k]+=Sample(1,0);
                }
                v.consume(received.data(),take);
            }
            v.finish();
            if(v.first!=begin)throw std::runtime_error("alignment");
        };
        replay(n+2*guard);
        for (auto k : {n-1,n+2}) {
            bool rejected=false;
            try {replay(k);} catch(const std::runtime_error&) {rejected=true;}
            if (!rejected) throw std::runtime_error("missed corruption");
        }
        // A split zero run, a reported RX packet loss and a second TX
        // pause. A wrong payload after the loss must still be rejected.
        std::vector<Sample> seq(50000);
        for(size_t k=0;k<seq.size();++k) seq[k]=Sample(k%32767,1);
        auto gaps=[&](bool corrupt) {
            Verifier v(seq,seq.size(),true);
            const std::vector<Sample> zero(16);
            v.consume(seq.data(),34000);
            v.consume(zero.data(),5);
            v.consume(zero.data(),7);
            v.consume(seq.data()+34000,2000);
            v.skip_rx(1020);
            v.consume(seq.data()+37020+unsigned(corrupt),2000);
            v.consume(zero.data(),16);
            v.consume(seq.data()+39020,seq.size()-39020);
            v.consume(zero.data(),3);
            v.finish();
            if(v.fill!=28 || v.gaps!=2 || v.skipped!=1020) throw std::runtime_error("gap totals");
        };
        gaps(false);
        bool rejected=false;
        try {gaps(true);} catch(const std::runtime_error&) {rejected=true;}
        if(!rejected) throw std::runtime_error("missed corruption after gap");
        std::cout<<"PASS_R1_COMPARATOR\n";
        return 0;
    }
    const bool loop = mode=="--loopback" || recover;
    auto radio=uhd::usrp::multi_usrp::make("type=u230,addr=0,master_clock_rate="+std::to_string(rate)+",tx_mode="
                                         +(loop?"r1_loopback":"muted"));
    if (radio->get_rx_num_channels()!=1 || radio->get_tx_num_channels()!=1 ||
        radio->get_rx_rate()!=rate || radio->get_tx_rate()!=rate)
        throw std::runtime_error("not R1 duplex");
    uhd::stream_args_t args("sc16","sc16");
    args.channels={0};
    auto tx=radio->get_tx_stream(args);
    auto rx=radio->get_rx_stream(args);
    radio->set_time_now(uhd::time_spec_t(0.));
    uhd::stream_cmd_t cmd(uhd::stream_cmd_t::STREAM_MODE_START_CONTINUOUS);
    cmd.stream_now=false;
    cmd.time_spec=uhd::time_spec_t::from_ticks(start,rate);
    rx->issue_stream_cmd(cmd);
    std::atomic<bool> cancel{false};
    auto send=std::async(std::launch::async,[&] {
        size_t pos=0;
        unsigned paused=0;
        while(pos<n && !cancel.load()) {
            if(recover && paused<2 && pos>=n/3*(paused+1)) {
                const auto ms=paused++ ? 320 : 80;
                std::cerr<<"R1_PAUSE tx_sample="<<pos<<" ms="<<ms<<'\n';
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            }
            uhd::tx_metadata_t md{};
            md.start_of_burst=md.has_time_spec=pos==0;
            md.time_spec=uhd::time_spec_t::from_ticks(start+guard,rate);
            const auto count=std::min({chunk,n-pos,period-pos%period});
            md.end_of_burst=pos+count==n;
            const auto m=tx->send(data.data()+pos%period,count,md,1.0);
            if (!m || m>count) throw std::runtime_error("TX stalled at "+std::to_string(pos));
            pos+=m;
        }
        if (pos && pos<n) {
            uhd::tx_metadata_t end{};
            end.end_of_burst=true;
            tx->send(data.data(),0,end,1.0);
        }
        // A successful EOB is synchronous: the plugin verified FPGA playback.
    });
    std::exception_ptr failure;
    try {
        size_t pos=0;
        bool paused=false, overflow=false;
        uint64_t next_report=10ULL*rate;
        while(pos<n+2*guard+verifier.fill) {
            if(both && !paused && pos>=n/2+verifier.fill) {
                paused=true;
                std::cerr<<"R1_PAUSE rx_sample="<<pos<<" ms=180\n";
                std::this_thread::sleep_for(std::chrono::milliseconds(180));
            }
            uhd::rx_metadata_t md;
            const auto m=rx->recv(received.data(),std::min(chunk,n+2*guard+verifier.fill-pos),md,1.0,false);
            if(paused && !overflow && !m && md.error_code==uhd::rx_metadata_t::ERROR_CODE_OVERFLOW) {
                overflow=true;
                continue;
            }
            if(overflow && m && md.has_time_spec) {
                const auto missing=md.time_spec.to_ticks(rate)-start-int64_t(pos);
                if(missing<=0 || missing>rate/3 || pos+missing>=2*n/3+verifier.fill)
                    throw std::runtime_error("RX gap outside injection window");
                verifier.skip_rx(size_t(missing));
                pos+=size_t(missing);
                overflow=false;
                std::cerr<<"R1_RX_RESUME lost="<<missing<<" tick="<<start+pos<<'\n';
            }
            if (!m || md.error_code!=uhd::rx_metadata_t::ERROR_CODE_NONE || !md.has_time_spec ||
                md.time_spec.to_ticks(rate)!=start+int64_t(pos))
                throw std::runtime_error("RX discontinuity at "+std::to_string(pos)+" "+md.strerror());
            if(loop)verifier.consume(received.data(),m);
            pos+=m;
            if (pos>=next_report) {
                std::cerr<<"R1_PROGRESS rx_samples="<<pos<<" rx_seconds="<<pos/rate
                         <<" last_rx_tick="<<start+pos-1<<'\n';
                next_report+=10ULL*rate;
            }
        }
    } catch (...) { cancel=true; failure=std::current_exception(); }
    try {send.get();} catch(const std::exception& e) {
        std::cerr<<"TX_ERROR "<<e.what()<<'\n';
        if (!failure) failure=std::current_exception();
    }
    try {rx->issue_stream_cmd(uhd::stream_cmd_t(uhd::stream_cmd_t::STREAM_MODE_STOP_CONTINUOUS));}
    catch(const std::exception& e) {
        std::cerr<<"STOP_ERROR "<<e.what()<<'\n';
        if (!failure) failure=std::current_exception();
    }
    if (failure) std::rethrow_exception(failure);
    if (loop) {
        verifier.finish();
        if(recover) {
            if(verifier.gaps<2 || verifier.fill<size_t(rate/4))
                throw std::runtime_error("did not exercise both starvation windows");
            std::cout<<"R1_RESUMED gaps="<<verifier.gaps<<" zero_fill_samples="<<verifier.fill<<'\n';
        }
        const auto first=verifier.first;
        if(both && !verifier.skipped) throw std::runtime_error("no RX overflow observed");
        std::cout<<"R1_LOOPBACK verified="<<n-verifier.skipped<<" delay_ticks="<<int64_t(first)-int64_t(guard)
                 <<" skipped="<<verifier.skipped<<'\n';
    }
    std::cout<<"PASS_R1_DUPLEX mode="<<mode<<" rx="<<n+2*guard+verifier.fill-verifier.skipped<<" tx="<<n
             <<" padding=3 first_tx="<<start+guard<<" last_tx="<<start+guard+n+2+verifier.fill<<'\n';
    return 0;
} catch (const std::exception& e) {std::cerr<<"R1_FAILED "<<e.what()<<'\n';return 1;}
