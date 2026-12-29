#include "../src/driver/U230/u230_channel_mode.hpp"
#include <map>
#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>
using namespace sdr::driver::u230;
static void check(bool x) { if(!x)throw std::runtime_error("channel mode assertion"); }
template<class F> static void rejected(F f) { bool caught=false;try{f();}catch(const std::exception&){caught=true;}check(caught); }
int main() {
    for(uint32_t mask: {1u,2u,3u})for(bool tx: {false,true}) {
        check(valid_channel_mask(mask));check(channel_count(mask)==(mask==3?2u:1u));
        check(physical_channel(mask,0)==(mask==2?1u:0u));
        if(mask==3)check(physical_channel(mask,1)==1);
        else rejected([&]{physical_channel(mask,1);});
        check(ticks_per_packet(mask)==(mask==3?510u:1020u));
        std::map<uint32_t,uint32_t> regs{{0x44a20004,0x1e03},{0x44a20104,0x1f},{0x44a20010,1},{0x44a20110,1}};
        unsigned writes=0;
        auto read=[&](uint32_t a){return regs[a];};
        auto write=[&](uint32_t a,uint32_t v){check(a==0x44a20010 || a==0x44a20110);++writes;regs[0x44a20010]=regs[0x44a20110]=v;};
        prepare_channel_mode(tx,mask,61440000,false,0,0,read,write);
        check(writes==1 && regs[0x44a20010]==mask && regs[0x44a20110]==mask);
        prepare_channel_mode(!tx,mask,61440000,true,mask,61440000,read,write);check(writes==1);
        for(uint32_t other: {1u,2u,3u})if(other!=mask)
            rejected([&]{prepare_channel_mode(tx,other,61440000,true,mask,61440000,read,write);});
        rejected([&]{prepare_channel_mode(tx,mask,30720000,true,mask,61440000,read,write);});
        check(writes==1);
        regs[tx?0x44a20010:0x44a20110]=0;
        rejected([&]{prepare_channel_mode(!tx,mask,61440000,true,mask,61440000,read,write);});
        regs[0x44a20004]=0x603;regs[0x44a20104]=7;
        if(mask==2)rejected([&]{prepare_channel_mode(tx,mask,61440000,false,0,0,read,write);});
        else prepare_channel_mode(tx,mask,61440000,false,0,0,read,write);
        regs[0x44a20004]=0x1e03; // inconsistent capabilities fail closed
        rejected([&]{prepare_channel_mode(tx,mask,61440000,false,0,0,read,write);});
        const uint64_t first=0x1ffffff00ull;
        check(checked_last_tick(first,65538,ticks_per_packet(mask))==first+65538*ticks_per_packet(mask)-1);
    }
    for(uint32_t mask: {0u,4u,0x10002u,0xffffffffu})check(!valid_channel_mask(mask));
    rejected([]{channel_count(0);});
    rejected([]{checked_last_tick(UINT64_MAX-500,1,1020);});
    rejected([]{checked_last_tick(0,0,1020);});
    using Clock=std::chrono::steady_clock;
    const auto anchor=Clock::time_point(std::chrono::seconds(1));
    // Reproduce the 25 PRB case. A 1.522 ms snapshot overlaps the
    // requested tick even though the returned counter has 6224 ticks left.
    const auto sample = [&](uint64_t tick, unsigned us){
        return TxClockSample{tick,anchor,anchor+std::chrono::microseconds(us)};
    };
    // A 421 us snapshot midpoint would release the second DMA 210 us
    // late, after the first 16 packets (133 us) have already run out.
    for (auto rate : {61440000u,122880000u}) {
        const auto step=rate==61440000 ? 510u : 1020u;
        const auto first=uint64_t(rate)/500;
        const auto expected=anchor+std::chrono::milliseconds(2);
        check(tx_continuation_deadline(sample(0,421),first,rate,step)==expected);
        check(tx_continuation_deadline(sample(first,421),first,rate,step)==sample(first,421).after);
        const auto bounded=tx_continuation_deadline(sample(0,1200),first,rate,step);
        check(bounded>expected+std::chrono::microseconds(330) &&
              bounded<expected+std::chrono::microseconds(340));
    }
    unsigned calls=0;
    auto good=tx_launch_sample(803406,7680000,[&]{++calls;return sample(797182,120);});
    check(good.tick==797182 && calls==1);
    calls=0;
    auto refreshed=tx_launch_sample(803406,7680000,[&]{
        return ++calls==1 ? sample(797182,1522) : sample(801000,100);
    });
    check(refreshed.tick==801000 && calls==2);
    calls=0;
    rejected([&]{tx_launch_sample(803406,7680000,[&]{
        return ++calls==1 ? sample(797182,1522) : sample(803406,100);
    });});
    check(calls==2);
    calls=0;
    rejected([&]{tx_launch_sample(803406,7680000,[&]{++calls; return sample(797182,1522);});});
    check(calls==2);
    calls=0;
    check(tx_launch_sample(0,7680000,[&]{++calls;return sample(797182,1522);}).tick==797182 && calls==1);
    check(checked_startup_deadline(anchor,61440000,61440000)==anchor+std::chrono::seconds(1));
    check(checked_startup_deadline(anchor,3,2)==anchor+std::chrono::milliseconds(1500));
    check(sdr::api::u230ScaleTime(UINT64_MAX, UINT64_MAX, UINT64_MAX) == UINT64_MAX);
    check(sdr::api::u230ScaleTime(UINT64_MAX, 2, 3) == 12297829382473034410ull);
    rejected([]{sdr::api::u230ScaleTime(UINT64_MAX, 2, 1);});
    check(checked_startup_deadline(Clock::time_point::min(), 1, 1) ==
          Clock::time_point::min() + std::chrono::seconds(1));
    rejected([&]{checked_startup_deadline(anchor,UINT64_MAX,1);});
    rejected([&]{checked_startup_deadline(anchor,UINT64_MAX,61440000);});
    rejected([&]{checked_startup_deadline(Clock::time_point::max()-std::chrono::nanoseconds(10),1,1);});
    rejected([&]{checked_startup_deadline(anchor,1,0);});
    rejected([&]{checked_startup_deadline(anchor,0,61440000);});
    std::cout<<"PASS_CHANNEL_MODE masks, paired readback, both startup orders, legacy, 64-bit time\n";
}
