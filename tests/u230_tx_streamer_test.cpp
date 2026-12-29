#include "U230/u230_tx_streamer.hpp"
#include "U230/u230_tx_dma_pump.hpp"
#include <deque>
#include "U230/u230_iq_protocol.hpp"
#include "sdr/api/Device.hpp"
#include <array>
#include <atomic>
#include <future>
#include <cstdlib>
#include <utility>
#include <limits>
#include <iostream>
#include <stdexcept>
#ifdef __linux__
#include <sched.h>
#include <unistd.h>
#endif

using namespace sdr::api;
using namespace sdr::driver;
using namespace std::chrono_literals;

static void check(bool ok, const char* message)
{
    if (!ok) throw std::runtime_error(message);
}

template<class Exception, class Function> static void rejects(Function call)
{
    try { call(); } catch (const Exception&) { return; }
    throw std::runtime_error("expected rejection");
}

static void check_realtime_launch()
{
    // No second subframe or EOB: the first must suffice for a DMA launch.
    std::promise<void> submitted;
    auto ready = submitted.get_future();
    u230_tx_streamer live([&](const auto& options, const auto& source) {
        check(options.packets_per_dma == 3840 / 1020, "TX must batch the full packets of one subframe");
        U230TxStreamReport report;
        report.first_tick = options.first_tick;
        std::array<uint8_t,4080> payload{};
        while (source(payload.data(), payload.size(), report.samples_per_channel)) {
            report.samples_per_channel += 1020;
            if (++report.packets == options.packets_per_dma) submitted.set_value();
        }
        return report;
    }, [] { return 3840000u; }, true, 128, 64);
    live.set_channel_mask(1);
    live.enable_realtime_tx();
    check(!live.running(), "realtime setup owns a stream before START");
    rejects<std::invalid_argument>([&] { live.set_start_tick(0); });
    live.set_start_tick(399360);
    live.set_stream_tx_start();
    check(live.timed_sample_rate_hz()==3840000, "missing active timebase");
    rejects<std::logic_error>([&] { live.enable_realtime_tx(); });
    std::array<float,7680> frame{};
    const void* iq[]{frame.data()};
    tx_packet_metadata md{};
    md.flags_valid = md.has_time = md.start_of_burst = true;
    md.timestamp = 399360;
    check(live.send_for_with_metadata({iq,1},3840,MICRORF_FORMAT_FLOAT32,md,10ms)==3840, "short TX subframe");
    const bool launched = ready.wait_for(100ms)==std::future_status::ready;
    live.set_stream_tx_stop();
    check(!live.timed_sample_rate_hz(), "stale timebase after stop");
    check(launched, "timed TX needs additional subframes before first DMA");
    check(live.playback_report().first_tick==399360 && live.total_played_samples()==4080,
          "timed stream changed target or padded before STOP");
    live.enable_realtime_tx();
    live.set_stream_tx_stop();
    check(!live.running(), "unused realtime worker did not retire");
    u230_tx_streamer failed([](const auto&,const auto&) -> U230TxStreamReport {
        throw std::runtime_error("late launch");
    }, [] {return 3840000u;}, true, 8, 4);
    failed.enable_realtime_tx();
    failed.set_channel_mask(1);
    failed.set_start_tick(399360);
    failed.set_stream_tx_start();
    failed.send_for_with_metadata({iq,1},3840,MICRORF_FORMAT_FLOAT32,md,10ms);
    rejects<std::runtime_error>([&]{ failed.set_stream_tx_stop(); });
    rejects<std::runtime_error>([&]{ (void)failed.timed_sample_rate_hz(); });
}

static void check_single_cf32_packet_boundaries()
{
    // A rejected write must leave both the partial packet and the next tick intact.
    constexpr size_t count = 2047;
    std::vector<float> input(count * 2 + 1);
    auto* values = input.data() + 1;
    for (size_t i=0; i<count*2; ++i)
        values[i] = (int((i * 113) % 4099) - 2049) / 1600.f;
    values[1] = -1.f;
    values[2] = 1.f;
    values[3] = 0.5f;
    u230_tx_streamer tx([&](const auto&, const auto& source) {
        U230TxStreamReport report;
        std::array<uint8_t,4080> payload{};
        while (source(payload.data(), payload.size(), report.samples_per_channel)) {
            for (size_t i=0; i<1020; ++i) {
                const size_t n = report.samples_per_channel+i;
                int16_t re, im;
                u230::decode_sc16(payload.data()+4*i, true, re, im);
                check(re == (n<count ? u230::cf32_to_sc16(values[2*n]) : 0) &&
                      im == (n<count ? u230::cf32_to_sc16(values[2*n+1]) : 0),
                      "single TX CF32 order, saturation, rejection or padding mismatch");
            }
            report.samples_per_channel += 1020;
            ++report.packets;
        }
        return report;
    }, [] { return 30720000u; }, true, 16, 16);
    tx.set_channel_mask(1);
    tx.set_start_tick(12345);
    tx.set_stream_tx_start();
    tx_packet_metadata md{};
    md.flags_valid = md.has_time = true;
    md.timestamp = 12345;
    const auto write = [&](const float* ptr, size_t samples) {
        const void* buf[]{ptr};
        return tx.send_for_with_metadata({buf,1}, samples, MICRORF_FORMAT_FLOAT32, md, 10ms);
    };
    check(write(values,3)==3,"short CF32 head");
    md.timestamp += 3;
    std::vector<float> bad(2044, .75f);
    for (auto invalid : {std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity(),
                         std::numeric_limits<float>::quiet_NaN()}) {
        bad.back() = invalid;
        rejects<u230::iq_protocol_error>([&]{write(bad.data(),1022);});
    }
    check(write(values+6,count-3)==count-3,"short CF32 tail");
    tx.set_stream_tx_stop();
    check(tx.playback_report().packets==3,"rejected TX left queued samples");
}

#ifndef _WIN32
// Hold back the next application write until the last complete packet of
// this one reaches SUBMIT. The 600-sample tail must wait for real data.
static void check_ready_dma(unsigned channels, unsigned extra, bool buffered, bool early,
                            const char* policy="legacy")
{
    const unsigned mtu = 1020 / channels;
    const unsigned tail = channels == 1 ? 600 : 300;
    const uint64_t first = 0x1ffffff00ULL;
    std::promise<void> delivered;
    auto ready = delivered.get_future();
    std::vector<unsigned> lengths;
    unsigned packets = 0, markers = 0, starts = 0;
    u230_tx_streamer tx([&](const auto& opts, const U230TxPacketSource& source) {
        std::array<std::array<uint8_t,3*4096>,16> ring{};
        std::deque<u230::QueuedTxCompletion> pending;
        check(opts.packets_per_dma==3 && opts.queue_depth==16, "unexpected TX geometry");
        return u230::run_tx_ordered_pump(opts,opts.first_tick,std::chrono::steady_clock::now(),
            500ms,[&](unsigned s){ return ring.at(s).data(); },
            [&](unsigned s, unsigned bytes) {
                pending.push_back({s,bytes,0});
                if (bytes==16) {
                    check(s==15 && packets==4+extra,"early EOB or missing data");
                    ++markers;
                    return;
                }
                lengths.push_back(bytes/4096);
                for (unsigned i=0;i<bytes;i+=4096) {
                    const auto* packet=ring.at(s).data()+i;
                    const auto h=u230::decode_iq_header(packet,4096,true);
                    check(h.seq==packets && h.timestamp==first+packets*mtu,"TX sequence or tick");
                    for (unsigned t=0;t<mtu;++t) {
                        int16_t re,im;
                        u230::decode_sc16(packet+16+4*t*channels,true,re,im);
                        check(re==(packets==3+extra && t>=tail ? 22 : 11),"padded or reordered IQ");
                    }
                    ++packets;
                }
                if (packets==3+extra) delivered.set_value();
            },[&](auto){ auto c=pending.front(); pending.pop_front(); return c; },
            [&]{ ++starts; },{},[](auto,bool){return false;},{},buffered,source).report;
    },[]{return 7680000u;},true,16,1);
    setenv("IQTAXI_U230_RT_TX_MAX_PACKETS","3",1);
    setenv("IQTAXI_U230_RT_TX_POLICY",policy,1);
    setenv("IQTAXI_U230_RT_TX_READY",early && !std::strcmp(policy,"legacy") ? "1" : "0",1);
    tx.set_channel_mask(channels==1 ? 1 : 3);
    tx.enable_realtime_tx();
    tx.set_start_tick(first);
    tx.set_stream_tx_start();
    std::vector<int16_t> iq(2*6*mtu,11);
    const void* buffers[]={iq.data(),iq.data()};
    const unsigned count=(3+extra)*mtu+tail;
    check(tx.send_for({buffers,channels},count,MICRORF_FORMAT_INT16,10ms)==count,"short first write");
    const bool submitted=early && ready.wait_for(100ms)==std::future_status::ready;
    std::fill(iq.begin(),iq.end(),22);
    check(tx.send_for({buffers,channels},mtu-tail,MICRORF_FORMAT_INT16,10ms)==mtu-tail,"short tail");
    tx.set_stream_tx_stop();
    unsetenv("IQTAXI_U230_RT_TX_READY");
    unsetenv("IQTAXI_U230_RT_TX_POLICY");
    unsetenv("IQTAXI_U230_RT_TX_MAX_PACKETS");
    check(!early || submitted,"complete TX packets waited for next application write");
    const auto expected=early ? std::vector<unsigned>{3,extra,1} : std::vector<unsigned>{3,extra+1};
    check(lengths==expected && markers==1 && starts==1,"wrong DMA lengths or marker count");
    check(tx.playback_report().last_tick==first+(4+extra)*mtu-1,"wrong last tick");
}

// Two producers share a small ring. Check each producer's order independently:
// scheduling can interleave writes, but cannot tear a dual-channel frame.
static void check_dual_publication()
{
    setenv("IQTAXI_U230_RT_TX_POLICY","batch",1);
    constexpr unsigned count = 510 * 60 + 7;
    unsigned seen[2]{};
    u230_tx_streamer tx([&](const auto&, const auto& source) {
        U230TxStreamReport report;
        std::array<uint8_t,4080> payload{};
        while (source(payload.data(),payload.size(),report.samples_per_channel)) {
            for (unsigned i=0; i<510; ++i) {
                int16_t a,b,c,d;
                u230::decode_sc16(payload.data()+8*i,true,a,b);
                u230::decode_sc16(payload.data()+8*i+4,true,c,d);
                if (report.samples_per_channel+i >= 2*count) {
                    check(!a && !b && !c && !d,"bad dual EOB padding");
                    continue;
                }
                check(a==1 || a==2,"unpublished TX frame");
                check(b==int(seen[a-1]) && c==-a && d==-b,"torn or reordered TX frame");
                ++seen[a-1];
            }
            ++report.packets;
            report.samples_per_channel+=510;
        }
        return report;
    },[]{return 61440000u;},true,5,1);
    tx.set_channel_mask(3);
    tx.enable_realtime_tx();
    tx.set_start_tick(100);
    tx.set_stream_tx_start();
    const auto write = [&](int16_t id) {
        std::vector<int16_t> a(count*2+1), b(count*2+1);
        for (unsigned i=0;i<count;++i) {
            a[2*i+1]=id; a[2*i+2]=int16_t(i);
            b[2*i+1]=-id; b[2*i+2]=-int16_t(i);
        }
        for (size_t pos=0;pos<count;) {
            const void* input[]{a.data()+2*pos+1,b.data()+2*pos+1};
            const auto n=tx.send_for({input,2},std::min<size_t>(1537,count-pos),MICRORF_FORMAT_INT16,500ms);
            check(n!=0,"dual TX writer stalled");
            pos+=n;
        }
    };
    auto writer=std::async(std::launch::async,write,1);
    write(2);
    writer.get();
    tx.set_stream_tx_stop();
    check(seen[0]==count && seen[1]==count && tx.playback_report().packets==121,"dual TX lost data");
    unsetenv("IQTAXI_U230_RT_TX_POLICY");
}

static void check_publication()
{
    setenv("IQTAXI_U230_LATENCY","1",1);
    setenv("IQTAXI_U230_RT_TX_POLICY","batch",1);
    u230_tx_streamer tx([](const auto&, const U230TxPacketSource& source) {
        const auto* live=source.target<u230::LiveTxSource>();
        check(live && live->take_ready,"missing batch source");
        U230TxStreamReport r;
        std::array<uint8_t,3*4096> data{};
        u230::TxPullTiming times[3]{};
        while (auto n=live->take_ready(live->stream,data.data()+16,3,times)) {
            for (unsigned i=0;i<n;++i) {
                const auto& t=times[i];
                check(t.ready_us>0 && t.ready_us<=t.published_us && t.published_us<=t.taken_us,
                      "unpublished TX packet or stale slot on wrap");
                check(t.entered_us<=t.locked_us && t.locked_us<=t.taken_us,"invalid TX lock time");
            }
            r.packets+=n;
            r.samples_per_channel+=n*1020;
        }
        return r;
    },[]{return 7680000u;},true,3,1);
    tx.set_channel_mask(1);
    std::array<int16_t,2*2041> data{};
    const void* buffers[]={data.data()};
    for (int close=0;close<3;++close) {
        tx.enable_realtime_tx();
        tx.set_start_tick(123);
        tx.set_stream_tx_start();
        tx_packet_metadata md{};
        md.flags_valid=true;
        for (unsigned i=0;i<8;++i) {
            md.end_of_burst=close==1 && i==7;
            for (size_t left=1021;left;) {
                auto n=tx.send_for_with_metadata({buffers,1},left,MICRORF_FORMAT_INT16,md,100ms);
                check(n && n<=left,"stalled at wrap");
                left-=n;
            }
        }
        if (close==2) {
            md.end_of_burst=true;
            tx.send_for_with_metadata({buffers,1},0,MICRORF_FORMAT_INT16,md,100ms);
        }
        tx.set_stream_tx_stop();
        check(tx.playback_report().packets==9,"lost STOP/EOB tail");
    }
    unsetenv("IQTAXI_U230_RT_TX_POLICY");
    unsetenv("IQTAXI_U230_LATENCY");
}

static void check_realtime_tx_batch()
{
    unsigned observed = 0;
    unsigned rate = 23040000;
    u230_tx_streamer tx([&](const auto& opts, const auto& source) {
        observed = opts.packets_per_dma;
        check(opts.queue_depth==16 && opts.first_tick==2304000, "TX cap changed depth or tick");
        std::array<uint8_t,4080> data{};
        U230TxStreamReport report;
        while (source(data.data(),data.size(),report.samples_per_channel)) {
            ++report.packets;
            report.samples_per_channel += 1020;
        }
        return report;
    }, [&] { return rate; }, true, 16, 1);
    tx.set_channel_mask(1);
    const char* key = "IQTAXI_U230_RT_TX_MAX_PACKETS";
    std::array<float,2040> iq{};
    const void* buffers[]{iq.data()};
    struct Case { const char* cap; unsigned hz, expected; };
    for (auto [cap, hz, expected] : {Case{"3",23040000,3}, {"32",23040000,22},
                                     {"auto",7680000,3}, {"auto",15360000,3},
                                     {"auto",23040000,3}, {"auto",30720000,4},
                                     {"3",30720000,3}, {"auto",1920000,1}}) {
        rate = hz;
        setenv(key, cap, 1);
        tx.enable_realtime_tx();
        tx.set_start_tick(2304000);
        tx.set_stream_tx_start();
        check(tx.send_for({buffers,1},1020,MICRORF_FORMAT_FLOAT32,10ms)==1020,"short TX cap write");
        tx.set_stream_tx_stop();
        check(observed == expected, "wrong TX batch");
    }
    unsetenv(key);
}

// The first 30 packets and the launch boundary retain TX3 geometry.
// Later groups can use four packets; the last short group must precede EOB.
static void check_auto_tx_preload()
{
    using clock=std::chrono::steady_clock;
    std::vector<unsigned> groups;
    std::promise<void> queued;
    auto ready=queued.get_future();
    const uint64_t first=0x1ffffff00ULL;
    unsigned sent=0;
    u230_tx_streamer tx([&](const auto& opts, const U230TxPacketSource& source) {
        check(opts.packets_per_dma==4 && opts.queue_depth==16, "auto TX geometry");
        check(ready.wait_for(500ms)==std::future_status::ready,"auto TX source timeout");
        std::array<std::array<uint8_t,4*4096>,16> ring{};
        std::deque<u230::QueuedTxCompletion> pending;
        const auto launch=clock::now()+50ms;
        return u230::run_tx_ordered_pump(opts,first,launch,500ms,
            [&](unsigned slot){return ring.at(slot).data();},
            [&](unsigned slot,unsigned bytes){
                pending.push_back({slot,bytes,0});
                if(bytes==16) {
                    check(slot==15 && sent==39,"misplaced EOB");
                    groups.push_back(0);
                    return;
                }
                check(slot<15 && bytes<=4*4096,"invalid auto DMA slot");
                if(sent>=30) check(clock::now()>=launch,"exceeded preload credit");
                groups.push_back(bytes/4096);
                for(unsigned pos=0;pos<bytes;pos+=4096){
                    const auto h=u230::decode_iq_header(ring[slot].data()+pos,4096,true);
                    check(h.seq==sent && h.timestamp==first+sent*1020,"auto TX discontinuity");
                    ++sent;
                }
            },[&](auto){auto c=pending.front();pending.pop_front();return c;},
            []{},{},[](auto,bool){return false;},{},false,source,{},nullptr,false,31).report;
    },[]{return 30720000u;},true,64,1);
    setenv("IQTAXI_U230_RT_TX_MAX_PACKETS","auto",1);
    setenv("IQTAXI_U230_RT_TX_READY","1",1);
    tx.set_channel_mask(1);
    tx.enable_realtime_tx();
    tx.set_start_tick(first);
    tx.set_stream_tx_start();
    std::vector<int16_t> iq(2*39*1020,11);
    for(size_t off=0;off<39*1020;) {
        const void* buffers[]{iq.data()+2*off};
        auto n=tx.send_for({buffers,1},39*1020-off,MICRORF_FORMAT_INT16,100ms);
        check(n && n<=39*1020-off,"auto TX short write");
        off+=n;
    }
    queued.set_value();
    tx.set_stream_tx_stop();
    check(groups==std::vector<unsigned>({3,3,3,3,3,3,3,3,3,3,3,4,2,0}),"auto TX transition");
    unsetenv("IQTAXI_U230_RT_TX_READY");
    unsetenv("IQTAXI_U230_RT_TX_MAX_PACKETS");
}
#endif

#ifdef __linux__
static void check_tx_worker_cpu()
{
    const auto key = "IQTAXI_U230_RT_TX_CPU";
    cpu_set_t original{}, after{};
    check(!sched_getaffinity(0,sizeof(original),&original),"read test CPU mask");
    const int cpu = sched_getcpu();
    cpu_set_t expected{};
    CPU_SET(cpu,&expected);
    bool pinned = false;
    u230_tx_streamer tx([&](const auto&,const auto& source) {
        cpu_set_t mask{};
        pinned = !sched_getaffinity(0,sizeof(mask),&mask) && CPU_EQUAL(&mask,&expected);
        std::array<uint8_t,4080> iq{};
        U230TxStreamReport report;
        while (source(iq.data(),iq.size(),report.samples_per_channel)) {
            report.samples_per_channel += 1020;
            ++report.packets;
        }
        return report;
    },[]{return 7680000u;},true,16,1);
    tx.set_channel_mask(1);
    tx.enable_realtime_tx();
    tx.set_start_tick(200000);
    for (auto value : {"-1","12x","", "999999999999","1,","1,,2",",2","1,-2","1,1"}) {
        setenv(key,value,1);
        rejects<std::invalid_argument>([&]{tx.set_stream_tx_start();});
    }
    // A standby worker can reject an unavailable CPU before consuming the
    // pending timestamp or accepting IQ, then retry the very same launch.
    if (sysconf(_SC_NPROCESSORS_CONF)<CPU_SETSIZE) {
        setenv(key,std::to_string(CPU_SETSIZE-1).c_str(),1);
        rejects<std::system_error>([&]{tx.set_stream_tx_start();});
    }
    setenv(key,std::to_string(cpu).c_str(),1);
    tx.set_stream_tx_start();
    std::array<int16_t,2040> iq{};
    const void* data[]={iq.data()};
    check(tx.send_for({data,1},1020,MICRORF_FORMAT_INT16,10ms)==1020,"short pinned TX");
    tx.set_stream_tx_stop();
    check(pinned && !sched_getaffinity(0,sizeof(after),&after) && CPU_EQUAL(&after,&original),
          "TX affinity must apply only to worker");
    for (int other=0;other<CPU_SETSIZE;++other) {
        if (other==cpu || !CPU_ISSET(other,&original)) continue;
        CPU_SET(other,&expected);
        auto list=std::to_string(cpu)+","+std::to_string(other);
        setenv(key,list.c_str(),1);
        for (bool standby : {true,false}) {
            pinned=false;
            if (standby) tx.enable_realtime_tx();
            tx.set_start_tick(220000);
            tx.set_stream_tx_start();
            check(tx.send_for({data,1},1020,MICRORF_FORMAT_INT16,100ms)==1020,"short TX");
            tx.set_stream_tx_stop();
            check(pinned && !sched_getaffinity(0,sizeof(after),&after) && CPU_EQUAL(&after,&original),
                  "TX worker CPU list changed or leaked to caller");
        }
        break;
    }
    unsetenv(key);
}
#endif

static void check_r1_tx()
{
    constexpr uint64_t first=0xfffffffeULL;
    u230_tx_streamer tx([](const auto& opt,const auto& source) {
        check(opt.sample_rate_hz==122880000 && opt.channel_mask==1 && opt.first_tick==first,
              "R1 TX profile");
        U230TxStreamReport report;
        report.first_tick=opt.first_tick;
        std::array<uint8_t,4080> payload;
        while(source(payload.data(), payload.size(), report.samples_per_channel)) {
            for(unsigned j=0;j<1020;++j) {
                const int sample=int(report.samples_per_channel)+j;
                int16_t i=0,q=0;
                u230::decode_sc16(payload.data()+4*j,true,i,q);
                check(sample<1021 ? (i==sample+1 && q==-sample-1) : (!i && !q),
                      "R1 TX sample order or EOB padding");
            }
            report.samples_per_channel+=1020;
            ++report.packets;
        }
        report.last_tick=report.first_tick+report.samples_per_channel-1;
        return report;
    }, []{return 122880000u;},false,8,2);
    tx.set_channel_mask(3);
    rejects<std::invalid_argument>([&]{ tx.set_stream_tx_start(); });
    tx.set_channel_mask(1);
    rejects<std::invalid_argument>([&]{ tx.set_start_tick(first+1); });
    tx.set_start_tick(first);
    tx.set_stream_tx_start();
    std::array<int16_t,2042> wave{};
    for(int j=0;j<1021;++j){wave[2*j]=j+1;wave[2*j+1]=-j-1;}
    const void* data[]{wave.data()};
    tx_packet_metadata md{};
    md.flags_valid=md.has_time=md.start_of_burst=md.end_of_burst=true;
    md.timestamp=first;
    check(tx.send_for_with_metadata({data,1},1021,MICRORF_FORMAT_INT16,md,100ms)==1021,"R1 TX short");
    tx.set_stream_tx_stop();
    check(tx.total_played_samples()==2040 && tx.playback_report().last_tick==first+2039,
          "R1 TX wrap or final pair");
}

#ifndef _WIN32
static void check_elastic_resume(bool dual)
{
    const unsigned channels=dual?2:1;
    const unsigned mtu=1020/channels;
    std::promise<void> drained;
    auto first = drained.get_future();
    u230_tx_streamer tx([&](const auto& options, const U230TxPacketSource& source) {
        const auto* live = source.target<u230::LiveTxSource>();
        check(live && live->idle_us, "missing elastic flag");
        U230TxStreamReport r;
        std::array<uint8_t,4080> payload{};
        while (source(payload.data(),payload.size(),r.samples_per_channel)) {
            int16_t i,q;
            u230::decode_sc16(payload.data(),true,i,q);
            check(i==int(r.packets+1) && q==0, "wrong packet after producer gap");
            ++r.packets;
            r.samples_per_channel+=mtu;
            if (r.packets==1) drained.set_value();
        }
        r.first_tick=options.first_tick;
        r.last_tick=r.first_tick+r.samples_per_channel-1+400;
        return r;
    }, [dual] {return dual?61440000u:122880000u;},dual,8,1,{},!dual);
    if (dual) tx.set_channel_mask(3);
    else {
        check(tx.get_num_channels()==1,"R1 should default to TX1");
        rejects<std::invalid_argument>([&]{ tx.set_channel_mask(3); });
    }
    tx.set_start_tick(30736320);
    setenv("IQTAXI_U230_TX_CONTINUITY","elastic",1);
    tx.set_stream_tx_start();
    unsetenv("IQTAXI_U230_TX_CONTINUITY");
    std::array<int16_t,2040> a{};
    const void* data[]{a.data(),a.data()};
    a[0]=1;
    check(tx.send_for({data,channels},mtu,MICRORF_FORMAT_INT16,100ms)==mtu,"first elastic packet");
    check(first.wait_for(1s)==std::future_status::ready,"elastic start failed");
    std::this_thread::sleep_for(320ms);
    tx_packet_metadata md{};
    md.flags_valid=md.has_time=true;
    md.timestamp=30736320+mtu;
    rejects<std::invalid_argument>([&] {
        tx.send_for_with_metadata({data,channels},mtu,MICRORF_FORMAT_INT16,md,100ms);
    });
    a[0]=2;
    check(tx.send_for({data,channels},mtu,MICRORF_FORMAT_INT16,100ms)==mtu,"resume after silence");
    tx.set_stream_tx_stop();
    check(tx.total_played_samples()==2*mtu && tx.playback_report().last_tick==30736320+2*mtu+399,
          "elastic report lost zero-fill interval");
}
#endif

int main()
try {
    check_r1_tx();
#ifdef __linux__
    check_tx_worker_cpu();
#endif
#ifndef _WIN32
    check_elastic_resume(false);
    check_elastic_resume(true);
    check_publication();
    check_dual_publication();
    check_realtime_tx_batch();
    check_auto_tx_preload();
    for (const auto* mode : {"batch","feedback"})
        for (unsigned ch : {1u,2u})
            for (bool buffered : {false,true})
                check_ready_dma(ch,2,buffered,true,mode);
    u230::TxWatermark wm(3);
    auto probe=[&](unsigned n,int64_t us) { wm.observe((n<<16)|0x81u,us); };
    probe(64000,100000);
    probe(8464,200000); // modulo wrap, 10000 units low
    check(wm.limit==3,"single low window caused a reduction");
    probe(18464,300000);
    check(wm.limit==2,"sustained low water ignored");
    probe(28464,400000);probe(38464,500000);
    check(wm.limit==1,"minimum DMA batch");
    for (int i=1;i<=4;++i) probe(38464,500000+i*100000);
    check(wm.limit==1,"premature recovery");
    probe(38464,1000000);
    check(wm.limit==2,"healthy windows did not restore batch");
    probe(48464,2000000);
    probe(58464,2100000);
    check(wm.limit==2,"stale probe used as current water level");
    for (bool buffered : {false,true})
        for (unsigned channels : {1u,2u})
            for (unsigned extra : {1u,2u})
                for (bool early : {false,true})
                    check_ready_dma(channels,extra,buffered,early);
#endif
    check_single_cf32_packet_boundaries();
    check_realtime_launch();
    std::atomic<unsigned> starts{0};
    std::atomic<uint64_t> expected_first_tick{0};
    for (uint8_t mask : {1, 2, 3}) {
        const unsigned channels = mask == 3 ? 2 : 1;
        const unsigned mtu = 1020 / channels;
        u230_tx_streamer tx([&](const auto& options, const auto& source) {
            ++starts;
            check(options.channel_mask == mask && !options.packet_count &&
                  options.sample_rate_hz == 4000000 &&
                  options.packets_per_dma == 16 &&
                  options.first_tick == expected_first_tick.load(), "wrong hardware session options");
            U230TxStreamReport report;
            report.first_tick = options.first_tick;
            std::array<uint8_t, 4080> payload{};
            while (source(payload.data(), payload.size(), report.samples_per_channel)) {
                int16_t i, q;
                for (unsigned t = 0; t < mtu; ++t) {
                    u230::decode_sc16(payload.data() + 4 * t * channels, true, i, q);
                    check(i == t && q == -1000, "wrong SC16 data or lane order");
                    if (channels == 2) {
                        u230::decode_sc16(payload.data() + 4 * (t * channels + 1), true, i, q);
                        check(i == -3000 && q == 4000, "wrong second channel");
                    }
                }
                ++report.packets;
                report.samples_per_channel += mtu;
            }
            return report;
        }, [] { return 4000000u; }, true, 4, 4);
        tx.set_channel_mask(mask);
        check(tx.get_max_num_samps() == mtu && tx.get_num_channels() == channels, "wrong MTU");
        expected_first_tick = 0;
        tx.set_stream_tx_start();
        tx.set_stream_tx_stop();
        check(tx.playback_report().packets == 0, "empty stream played samples");
        tx.set_stream_tx_start();
        std::vector<int16_t> a(2 * mtu), b(2 * mtu);
        for (unsigned i = 0; i < mtu; ++i) {
            a[2 * i] = i; a[2 * i + 1] = -1000;
            b[2 * i] = -3000; b[2 * i + 1] = 4000;
        }
        const void* bufs[]{a.data(), b.data()};
        tx_streamer::buffs_type buffers(bufs, channels);
        uint64_t tick = 0;
        check(tx.send(buffers, 7, tick, MICRORF_FORMAT_INT16) == 7,
              "partial application write was not buffered");
        const void* tail[]{a.data() + 14, b.data() + 14};
        check(tx.send(tx_streamer::buffs_type(tail, channels), mtu - 7, tick,
                      MICRORF_FORMAT_INT16) == mtu - 7,
              "partial application writes did not complete a hardware packet");
        for (unsigned i = 0; i < 3; ++i)
            check(tx.send(buffers, mtu, tick, MICRORF_FORMAT_INT16) == mtu, "short application write");
        tx.set_stream_tx_stop();
        check(tx.playback_report().packets == 4, "STOP dropped assembled packets");

        const uint64_t first_tick = 900000 + mask * 10000;
        expected_first_tick = first_tick;
        tx.set_start_tick(first_tick);
        tx.set_stream_tx_start();
        tx_packet_metadata metadata;
        metadata.flags_valid = true;
        metadata.has_time = true;
        metadata.start_of_burst = true;
        metadata.timestamp = first_tick + 1;
        rejects<std::invalid_argument>([&] {
            tx.send_for_with_metadata(buffers, mtu, MICRORF_FORMAT_INT16, metadata, 1ms);
        });
        metadata.timestamp = first_tick;
        check(tx.send_for_with_metadata(buffers, 7, MICRORF_FORMAT_INT16, metadata, 1ms) == 7,
              "timed first fragment was not queued");
        metadata.start_of_burst = false;
        metadata.timestamp = first_tick + 7;
        check(tx.send_for_with_metadata(tx_streamer::buffs_type(tail, channels), mtu - 7,
                                        MICRORF_FORMAT_INT16, metadata, 1ms) == mtu - 7,
              "contiguous timed fragment did not complete its packet");
        metadata.timestamp = first_tick + mtu + 1;
        rejects<std::invalid_argument>([&] {
            tx.send_with_metadata(buffers, mtu, tick, MICRORF_FORMAT_INT16, metadata);
        });
        metadata.timestamp = first_tick + mtu;
        check(tx.send_with_metadata(buffers, mtu, tick, MICRORF_FORMAT_INT16, metadata) == mtu,
              "contiguous timed packet was not queued");
        metadata.timestamp = first_tick + 2 * mtu;
        metadata.end_of_burst = true;
        check(tx.send_with_metadata(buffers, mtu, tick, MICRORF_FORMAT_INT16, metadata) == mtu,
              "timed EOB packet was not queued");
        tx.set_stream_tx_stop();
        check(tx.playback_report().packets == 3 &&
              tx.playback_report().first_tick == first_tick,
              "timed burst did not drain at its requested first tick");
    }
    check(starts == 6, "empty stream touched hardware or a nonempty stream was skipped");

    bool checked_padding = false;
    u230_tx_streamer eob([&](const auto&, const auto& source) {
        std::array<uint8_t, 4080> payload{};
        U230TxStreamReport report;
        while (source(payload.data(), payload.size(), report.samples_per_channel)) {
            int16_t i, q;
            for (unsigned t = 0; t < 510; ++t) {
                u230::decode_sc16(payload.data() + 8 * t, true, i, q);
                if (t < 3) check(i == int(t) && q == -1000, "EOB changed buffered IQ data");
                else check(i == 0 && q == 0, "EOB padding was not zero");
            }
            checked_padding = true;
            ++report.packets;
            report.samples_per_channel += 510;
        }
        return report;
    }, [] { return 4000000u; }, true, 2, 2);
    eob.set_channel_mask(3);
    eob.set_stream_tx_start();
    std::vector<int16_t> eob_a(6), eob_b(6);
    for (unsigned i = 0; i < 3; ++i) {
        eob_a[2 * i] = i; eob_a[2 * i + 1] = -1000;
    }
    const void* eob_buffers[]{eob_a.data(), eob_b.data()};
    tx_streamer::buffs_type eob_refs(eob_buffers, 2);
    uint64_t eob_tick = 0;
    tx_packet_metadata eob_metadata;
    eob_metadata.flags_valid = true;
    eob_metadata.end_of_burst = true;
    check(eob.send_with_metadata(eob_refs, 3, eob_tick, MICRORF_FORMAT_INT16, eob_metadata) == 3,
          "short EOB write was not accepted");
    eob.set_stream_tx_stop();
    check(checked_padding && eob.playback_report().packets == 1 &&
          eob.playback_report().samples_per_channel == 510,
          "short EOB did not pad and drain one hardware packet");
    eob.set_stream_tx_start();
    check(eob.send(eob_refs, 3, eob_tick, MICRORF_FORMAT_INT16) == 3,
          "short STOP write was not accepted");
    eob.set_stream_tx_stop();
    check(eob.playback_report().packets == 1 &&
          eob.playback_report().samples_per_channel == 510,
          "short STOP did not pad and drain one hardware packet");

    std::promise<void> entered, release;
    auto released = release.get_future();
    u230_tx_streamer slow([&](const auto&, const auto& source) {
        entered.set_value();
        released.wait();
        std::array<uint8_t, 4080> payload{};
        U230TxStreamReport report;
        while (source(payload.data(), payload.size(), report.samples_per_channel)) {
            int16_t i, q;
            u230::decode_sc16(payload.data(), true, i, q);
            check(i == 32767 && q == -16383, "wrong CF32 TX conversion");
            ++report.packets;
            report.samples_per_channel += 510;
        }
        return report;
    }, [] { return 4000000u; }, true, 2, 2);
    expected_first_tick = 0;
    std::vector<float> values(1020);
    for (size_t i = 0; i < values.size(); i += 2) { values[i] = 1.5f; values[i + 1] = -.5f; }
    const void* bufs[]{values.data(), values.data()};
    tx_streamer::buffs_type buffers(bufs, 2);
    uint64_t tick = 0;
    slow.set_stream_tx_start();
    for (unsigned i = 0; i < 2; ++i) check(slow.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32) == 510, "queue write failed");
    entered.get_future().wait();
    check(!slow.send_nonblocking(buffers, 510, tick, MICRORF_FORMAT_FLOAT32), "queue overcommitted");
    const auto before_timeout = std::chrono::steady_clock::now();
    check(!slow.send_for(buffers, 510, MICRORF_FORMAT_FLOAT32, 5ms) &&
          std::chrono::steady_clock::now() - before_timeout >= 5ms,
          "timed write did not wait for back-pressure");
    auto sender = std::async(std::launch::async, [&] { return slow.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32); });
    const auto blocked = sender.wait_for(10ms) == std::future_status::timeout;
    auto stopper = std::async(std::launch::async, [&] { slow.set_stream_tx_stop(); });
    const auto unblocked = sender.wait_for(500ms) == std::future_status::ready;
    release.set_value();
    stopper.get();
    check(blocked && unblocked && !sender.get() && slow.playback_report().packets == 2,
          "STOP did not wake blocked writer and drain accepted data");
    std::promise<void> failed;
    bool inject_failure = true;
    u230_tx_streamer stalled([&](const auto&, const auto& source) {
        std::array<uint8_t, 4080> payload{};
        U230TxStreamReport report;
        try {
            while (source(payload.data(), payload.size(), report.samples_per_channel)) {
                ++report.packets;
                report.samples_per_channel += 510;
            }
        } catch (...) {
            failed.set_value();
            throw;
        }
        check(!inject_failure, "application starvation was presented as normal EOB");
        return report;
    }, [] { return 4000000u; }, true, 1, 1);
    stalled.set_stream_tx_start();
    check(stalled.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32) == 510, "initial write failed");
    failed.get_future().wait();
    rejects<std::runtime_error>([&] { stalled.set_stream_tx_stop(); });
    rejects<std::logic_error>([&] { (void)stalled.playback_report(); });
    inject_failure = false;
    stalled.set_stream_tx_start();
    check(stalled.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32) == 510, "reopen write failed");
    stalled.set_stream_tx_stop();
    check(stalled.playback_report().packets == 1, "reopen reused old TX packets");
    stalled.start_after_reconfigure();
    check(stalled.send(buffers, 510, tick, MICRORF_FORMAT_FLOAT32) == 510, "reconfigured write failed");
    stalled.set_stream_tx_stop();
    check(stalled.playback_report().samples_per_channel == 510 && stalled.total_played_samples() == 1020,
          "RF reconfiguration did not preserve a separate cumulative playback count");
    stalled.set_stream_tx_start();
    stalled.set_stream_tx_stop();
    check(stalled.total_played_samples() == 0, "explicit TX START retained previous playback count");
    std::cout << "U230 native TX packet streamer checks passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
