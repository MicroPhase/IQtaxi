#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

namespace sdr { namespace driver { namespace u230 {
inline bool latency_enabled() {
    const auto* value = std::getenv("IQTAXI_U230_LATENCY");
    return value && !std::strcmp(value,"1");
}
inline int64_t monotonic_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
// One owner per histogram. No allocation, logging or shared counters in observe().
// Upper bounds in microseconds (or slots). Keep signed extrema for overdue work.
struct Latency {
    static constexpr int64_t bounds[] = {-10000,-5000,-2000,-1000,-500,-250,-100,-50,-10,-1,0,
        1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,20,25,32,40,50,64,80,100,125,160,200,250,
        300,400,500,600,700,800,900,1000,1100,1200,1300,1400,1500,1750,2000,2250,2500,2750,
        3000,3250,3500,3750,4000,5000,7500,10000,15000,20000,50000,100000};
    std::array<uint64_t,sizeof(bounds)/sizeof(*bounds)+1> bins{};
    int64_t low=INT64_MAX,high=INT64_MIN;
    uint64_t n=0;
    void observe(int64_t x) {
        low=std::min(low,x); high=std::max(high,x); ++n;
        ++bins[std::lower_bound(std::begin(bounds),std::end(bounds),x)-bounds];
    }
    int64_t quantile(unsigned per_mille) const {
        uint64_t sum=0;
        for (size_t i=0;i+1<bins.size();++i)
            if ((sum+=bins[i])*1000 >= n*per_mille) return std::min(high,bounds[i]);
        return high;
    }
    void print(const char* name) const {
        if (n) std::fprintf(stderr,"U230_METRIC %s n=%llu min=%lld p99_upper=%lld p999_upper=%lld max=%lld\n",
             name,(unsigned long long)n,(long long)low,(long long)quantile(990),
             (long long)quantile(999),(long long)high);
        // Derive strict tail counts from existing bucket boundaries at teardown.
        const auto len = std::strlen(name);
        if (!n || len < 3 || std::strcmp(name+len-3, "_us")) return;
        uint64_t above=n;
        for (size_t i=0; i+1<bins.size() && bounds[i]<=3000; ++i) {
            above-=bins[i];
            if (bounds[i]==1000 || bounds[i]==2000 || bounds[i]==3000)
                std::fprintf(stderr,"U230_TAIL %s gt_us=%lld count=%llu n=%llu\n",
                    name,(long long)bounds[i],(unsigned long long)above,(unsigned long long)n);
        }
    }
};
struct SessionMetric : Latency {
    const char* name;
    explicit SessionMetric(const char* key): name(key) {}
    ~SessionMetric() { print(name); }
};
// The queued pump calls the consumer synchronously on its own thread.
inline thread_local int64_t rx_reap_us=0;
}}}
