#include "sdr/api/U230TxStreamer.hpp"
#include "sdr/api/DeviceCapabilities.hpp"
#include "sdr/api/U230ControlDevice.hpp"
#include "src/driver/U230/u230_control_protocol.hpp"
#include <ant_pcie.h>
#include <array>
#include <cstring>
#include <iostream>
#include <map>
#include <limits>
#include <stdexcept>
#include <thread>
#include <atomic>
#include <unistd.h>
#include "support/u230_noos_boundary.hpp"
using namespace sdr::api;
namespace p = sdr::driver::u230;
namespace {
void check(bool b,const char* m){if(!b)throw std::runtime_error(m);}
template<class E=std::exception,class F> void fails(F f,const char* m){try{f();}catch(const E&){return;}throw std::runtime_error(m);}
std::array<uint8_t,32> request{};
std::map<uint32_t,uint32_t> regs;
unsigned opens=0,commands=0;
uint32_t failed_axi_address=0;uint16_t failed_axi_status=0;
constexpr uint32_t t=0x44a20200, r=0x44a20300;
uint64_t now=0x9fffffff0ULL,last=0x2fffffff1ULL,applied=0;
uint32_t epoch=7,count=0,applied_count=0,applied_epoch=0;
bool armed=false,valid=false;
U230PpsSource source=U230PpsSource::Gps;
void snapshot(){
    regs[t+0x30]=uint32_t(now);regs[t+0x34]=uint32_t(now>>32);
    regs[t+0x38]=epoch;regs[t+0x3c]=uint32_t(last);regs[t+0x40]=uint32_t(last>>32);
    regs[t+0x44]=count;regs[t+0x48]=(uint32_t(source)<<2)|(valid?2:0)|(armed?1:0);
    regs[t+0x50]=applied_count;regs[t+0x54]=uint32_t(applied);regs[t+0x58]=uint32_t(applied>>32);regs[t+0x5c]=applied_epoch;
    regs[t+8]=4|(armed?2:0);
}
void apply(){applied=uint64_t(regs[t+0x14])|(uint64_t(regs[t+0x18])<<32);now=applied;++epoch;++applied_count;applied_epoch=epoch;armed=false;snapshot();}
void write(uint32_t a,uint32_t v){
    regs[a]=v;
    if(a==t+0x1c){
        ++commands;regs[t+0x24]=++regs[t+0x20];
        if(v==2)apply();
        if(v==3)armed=true;
        if(v==4)armed=false;
        if(v==5){source=U230PpsSource(regs[t+0x10]);valid=false;count=0;}
        snapshot();
    }
    if(a==r+0x1c){regs[r+0x24]=++regs[r+0x20];if(v==2){++regs[r+0xc];regs[r+0x34]=regs[r+0x10];source=U230PpsSource(regs[r+0x6c]);valid=false;snapshot();}}
}
}
struct fpga_t{int id;};
extern "C" fpga_t* fpga_open(int id){++opens;return new fpga_t{id};}
extern "C" void fpga_close(fpga_t* d){delete d;}
extern "C" int fpga_bl_h2c_ch(fpga_t*,unsigned ch,unsigned* data,unsigned n,long long){
    check(ch==0&&n==8,"capabilities used IQ DMA");std::memcpy(request.data(),data,32);return 8;
}
extern "C" int fpga_bl_c2h_ch(fpga_t*,unsigned ch,unsigned* data,unsigned n,long long){
    check(ch==0&&n==8,"capabilities used IQ DMA");std::array<uint8_t,32> out{};
    std::memcpy(out.data(),"U23R",4);out[4]=1;out[5]=request[5];
    p::put_u32(out,8,p::get_u32(request.data(),8));auto op=p::get_u16(request.data(),6);p::put_u16(out,12,op);
    auto a=p::get_u32(request.data(),12),v=p::get_u32(request.data(),16);
    if(request[5]==0){p::put_u32(out,16,p::product_u230);p::put_u32(out,20,0x2052201e);p::put_u32(out,24,15);p::put_u32(out,28,v);}
    else if(request[5]==p::target_axi){
        if(op==2)write(a,v);
        auto val=regs[a];
        if(op==3&&a>=0x44a00404&&a<=0x44a004c4&&(a-0x44a00404)%0x40==0){
            auto expected=noos_boundary::loop?AXI_ADC_PN_CUSTOM:AXI_ADC_PN9;
            val=noos_boundary::pn[(a-0x44a00404)/0x40]==expected?0:AXI_ADC_PN_ERR;
        }
        p::put_u32(out,16,val);
        // Hardware time moves between host reads; only the frozen mailbox
        // snapshot may provide the public high/low words.
        if(a==t+0x30)now+=0x100000011ULL;
    }else if(request[5]==p::target_spi){
        if(op==2)regs[0x80000000+a]=v;
        p::put_u32(out,16,regs[0x80000000+a]);
    }else throw std::runtime_error("unexpected target");
    if(request[5]==p::target_axi && a==failed_axi_address)
        p::put_u16(out,6,failed_axi_status);
    std::memcpy(data,out.data(),32);return 8;
}
int main(){try{
    regs[t]=1;regs[t+4]=255;regs[t+8]=4;regs[r]=1;regs[r+4]=7;regs[r+8]=2;snapshot();
    auto d=Device::makeDevice("U230",std::to_string(300000+::getpid()));
    auto* c=queryU230Capabilities(*d);check(c,"missing optional capabilities");check(opens==1,"second hardware session");
    // Read-only runtime capability audit, through the SAME production session.
    regs[0x44a20000]=2;regs[0x44a20004]=0x3e03;
    regs[0x44a20100]=2;regs[0x44a20104]=0x1f;
    auto streams=c->getStreamCapabilities();
    const auto range=c->getSampleRateRange();
    check(range.minimum==2083334 && range.maximum==61440000 && range.step==1,"2R rate range");
    fails<std::invalid_argument>([&]{d->setSampleRate(92160000);},"2R accepted high rate");
    regs[0x44a20004]=0x1ee03;regs[0x44a20100]=regs[0x44a20104]=0;
    for (double hz : {2083000.,30720001.,61440001.,122881000.})
        fails<std::invalid_argument>([&]{d->setSampleRate(hz);},"R1 accepted incompatible rate");
    regs[0x44a20004]=0x3e03;regs[0x44a20100]=2;regs[0x44a20104]=0x1f;
    check(streams.finite_rx && streams.finite_tx && streams.timed_rx && streams.timed_tx,
          "known finite hardware capabilities lost");
    check(streams.rx_source_unbounded && streams.rx_source_stop && !streams.tx_source_stop,
          "RX source STOP confused with TX or DMA cancellation");
    check(streams.paired_mask2,"paired mask2 capabilities lost");
    check(!streams.dma_cancel && !streams.bounded_stop && !streams.continuous_rx &&
          !streams.continuous_tx && !streams.arbitrary_tail && !streams.generic_streamers,
          "unsupported lifecycle advertised");
    check(opens==1 && commands==0 && noos_boundary::initializations==0,
          "stream capability query opened/configured RF or time");
    regs[0x44a20100]=99;
    streams=c->getStreamCapabilities();
    check(!streams.finite_tx && !streams.timed_tx && !streams.paired_mask2,
          "unknown CSR version guessed compatible");
    regs[0x44a20100]=2;
    failed_axi_address=0x44a20100;failed_axi_status=p::status_bad_address;
    streams=c->getStreamCapabilities();
    check(streams.finite_rx && !streams.finite_tx && !streams.paired_mask2,
          "absent TX bank hid valid RX or fabricated TX");
    failed_axi_status=p::status_axi_error;
    fails<U230RemoteError>([&]{c->getStreamCapabilities();},"AXI error hidden as absent capability");
    failed_axi_address=0;failed_axi_status=0;
    check(c->getStreamCapabilities().finite_tx,"read-only capability error poisoned device");
    fails([&]{d->get_rx_stream();},"blocked generic RX streamer created");
#ifdef IQTAXI_TEST_U230_RX_STOP
    regs[0x44a20004] |= 0x4000;
    const auto rx = d->get_rx_stream();
    check(rx && rx == d->get_rx_stream(), "common RX streamer did not share the device session");
    rx->set_rx_enable_chan(2);
    check(rx->get_num_channels() == 1 && rx->get_request_num_samps() == 1020,
          "second physical RX channel was not compacted");
    regs[0x44a20004] &= ~0x4000;
#endif
    fails([&]{d->get_tx_stream();},"blocked generic TX streamer created");
#ifdef IQTAXI_TEST_U230_CANCEL
    regs[0x44a20104] |= 0x60;
    const auto tx = d->get_tx_stream();
    const auto tx_caps = queryU230TxStreamer(*tx);
    check(tx_caps && tx == d->get_tx_stream() && opens == 1,
          "common TX streamer did not use the shared device session");
    tx_caps->set_channel_mask(2);
    check(tx->get_num_channels() == 1 && tx->get_max_num_samps() == 1020,
          "second physical TX channel was not compacted");
    fails([&]{tx->set_stream_tx_start();},"uninitialized TX streamer armed the device");
    regs[0x44a20104] &= ~0x60;
#endif

    auto x=c->getTimeContext();check(x.snapshot.tick==0x9fffffff0ULL&&x.snapshot.last_pps_tick==last,"torn 64-bit time");
    check(!x.rate_valid&&x.sample_rate_hz==0,"uninitialized time rate advertised");
    fails([&]{c->getTimeLastPps();},"absent PPS silently valid");
    valid=true;++count;snapshot();check(c->getTimeLastPps()==last,"last PPS not delegated");
    auto clocks=c->getClockSources();check(clocks.size()==3,"unrouted 10MHz advertised");
    fails([&]{c->setClockSource(U230ClockSource::External10MHz);},"unrouted 10MHz accepted");
    c->setTimeSource(U230PpsSource::Gps);
    auto plan=c->armTimeNextPps(0x123456789abcdef0ULL);check(armed,"next PPS not armed");
    check(plan.application.target_tick==0x123456789abcdef0ULL,"target torn");
    auto before=commands;
    fails([&]{c->setTimeNow(0);},"armed overwrite allowed");
    fails([&]{c->initializeRf();},"armed RF init allowed");
    fails<U230StateError>([&]{d->setSampleRate(61440000);},"implicit init ignored armed PPS");
    fails([&]{c->configureRf({});},"armed RF config allowed");
    fails([&]{c->setClockSource(U230ClockSource::GpsPps);},"armed source change allowed");
    check(commands==before+1,"armed rejection submitted mutating time command"); // source read snapshots once
    fails([&]{c->waitTimeApplied(plan,std::chrono::milliseconds(0));},"absent PPS didn't time out");check(armed,"timeout cancelled hardware");
    fails([&]{c->waitTimeApplied(plan,std::chrono::milliseconds(100),[]{return true;});},"wait cancel ignored");check(armed,"wait cancel disarmed hardware");
    fails<std::invalid_argument>([&]{c->waitTimeApplied(plan,std::chrono::milliseconds(-1));},"negative wait accepted");
    // A waiter must not retain the configuration lock and block explicit
    // cancellation by another caller until the full timeout expires.
    std::atomic<bool> waiting{false},wait_failed{false};
    std::thread waiter([&]{try{c->waitTimeApplied(plan,std::chrono::milliseconds(500),[&]{waiting=true;return false;});}catch(const std::exception&){wait_failed=true;}});
    while(!waiting.load())std::this_thread::yield();
    const auto cancel_begin=std::chrono::steady_clock::now();
    c->cancelTimeNextPps();waiter.join();
    check(wait_failed&&std::chrono::steady_clock::now()-cancel_begin<std::chrono::milliseconds(250),"wait held lock across cancellation");
    check(!armed,"explicit cancel ignored");
    fails([&]{c->waitTimeApplied(plan,std::chrono::milliseconds(0));},"cancelled token accepted");
    plan=c->armTimeNextPps(0x100000002ULL);apply();
    auto s=c->waitTimeApplied(plan,std::chrono::milliseconds(0));check(s.applied_tick==0x100000002ULL,"application token not verified");
    c->setTimeNow(99);fails([&]{c->waitTimeApplied(plan,std::chrono::milliseconds(0));},"superseded plan accepted");
    auto cancelled_plan=c->armTimeNextPps(123);c->cancelTimeNextPps();
    auto replacement_plan=c->armTimeNextPps(123);apply();
    fails([&]{c->waitTimeApplied(cancelled_plan,std::chrono::milliseconds(0));},"cancelled token aliased an identical re-arm");
    c->waitTimeApplied(replacement_plan,std::chrono::milliseconds(0));
    const auto epoch_before_switch = epoch;
    const auto gps_generation = c->setClockSource(U230ClockSource::GpsPps);
    check(c->getClockSource() == U230ClockSource::GpsPps && epoch == epoch_before_switch + 1,
          "clock switch did not apply a new FPGA time epoch");
    check(c->getTimeSource() == U230PpsSource::Gps && applied == (uint64_t(regs[t+0x18]) << 32 | regs[t+0x14]),
          "clock switch changed the PPS source or did not load the requested time");
    check(c->setClockSource(U230ClockSource::GpsPps) == gps_generation && epoch == epoch_before_switch + 1,
          "reselecting the active clock reset tracking or the time epoch");
    failed_axi_address = t + 0x14;
    failed_axi_status = p::status_not_ready;
    fails([&]{c->setClockSource(U230ClockSource::Internal);},"failed time reload reported success");
    failed_axi_address = 0;
    failed_axi_status = 0;
    const auto committed_generation = c->getReferenceStatus().generation;
    check(c->getClockSource() == U230ClockSource::Internal && epoch == epoch_before_switch + 1,
          "test did not exercise a reference commit followed by a failed time reload");
    check(c->setClockSource(U230ClockSource::Internal) == committed_generation && epoch == epoch_before_switch + 2,
          "retry did not reload time without resetting the reference again");
    fails([&]{c->waitReferenceLocked(std::chrono::milliseconds(0));},"missing reference lock accepted");
    fails([&]{c->waitReferenceLocked(std::chrono::milliseconds(20),[]{return true;});},"reference wait cancel ignored");
    // RF tests use the real controller with the no-OS API boundary faked.
    // Analog tuning/calibration is deliberately not claimed by these tests.
    noos_boundary::axi_write=[](uint32_t a,uint32_t v){regs[a]=v;};
    noos_boundary::spi_write=[](uint16_t a,uint8_t v){regs[0x80000000+a]=v;};
    regs[0x44a10004]=15;regs[0x44a00000]=regs[0x44a04000]=0x80000;
    regs[0x44a00040]=regs[0x44a04040]=3;regs[0x44a0005c]=regs[0x44a0405c]=1;
    regs[0x80000000+REG_PRODUCT_ID]=PRODUCT_ID_9361;
    regs[0x80000247]=regs[0x80000287]=2;regs[0x80000000+REG_PARALLEL_PORT_CONF_3]=LVDS_MODE;
    U230Ad9361Options init;init.pn_observation_ms=100;
    auto report=c->initializeRf(init);check(report.sample_rate_hz==61440000,"RF init not applied");
    auto rf=c->getRfConfiguration();check(!rf.tx_enabled&&rf.tx_attenuation_mdB[0]==89750,"initialization enabled RF TX");
    auto context=c->getTimeContext();check(context.configuration_generation>0&&!context.rate_valid,"initialization reused old time rate");
    d->setTimestamp(0x100000001ULL,0);const auto expected_now=now;check(d->getTimeTicks()==expected_now,"legacy immediate timestamp/tick mapping");
    fails<std::invalid_argument>([&]{d->setTimestamp(0,2);},"unknown timestamp mode silently accepted");
    c->setTimeNow(0);check(c->getTimeContext().rate_valid,"explicit re-time not recorded");
    auto old=c->armTimeNextPps(1000);c->cancelTimeNextPps();
    d->setSampleRate(30720000);context=c->getTimeContext();
    check(noos_boundary::digital_sweeps==1,"sample-rate setter repeated the initialization LVDS sweep");
    check(regs[0x80000000+REG_RX_CLOCK_DATA_DELAY]==report.rx_delay &&
          regs[0x80000000+REG_TX_CLOCK_DATA_DELAY]==report.tx_delay,"rate change altered calibrated LVDS delays");
    check(context.sample_rate_hz==30720000&&!context.rate_valid,"new rate interpreted old epoch");
    check(context.configuration_generation>old.configuration_generation,"rate did not advance configuration generation");
    fails([&]{c->waitTimeApplied(old,std::chrono::milliseconds(0));},"old-rate plan accepted");
    // Verify a next-PPS application, not merely ARMED ACK, validates a new
    // rate's time context. A timeout alone must leave it invalid.
    auto rate_plan=c->armTimeNextPps(0);apply();
    c->cancelTimeNextPps(); // The PPS applied first; cancel cannot undo it.
    check(c->getTimeContext().rate_valid,"PPS-applied re-time didn't validate rate");
    c->waitTimeApplied(rate_plan,std::chrono::milliseconds(0));
    auto g=context.configuration_generation;
    c->setTimeNow(0);d->set_rx_freq(2300000000ULL,1);check(d->get_rx_freq(0)==2300000000ULL,"RX LO not shared");
    d->set_tx_freq(2500000000ULL,0);check(d->get_tx_freq(1)==2500000000ULL,"TX LO not shared");
    d->setSampleRate(2083334);
    check(d->getSampleRate()==2083333 && c->getTimeContext().sample_rate_hz==2083333,
          "minimum-rate readback not returned to callers");
    check(c->configureRf(c->getRfConfiguration()).sample_rate_hz==2083333,
          "minimum-rate readback could not be used in a subsequent RF update");
    d->setSampleRate(30720000);
    check(noos_boundary::initializations==1,"setter reinitialized AD9361");
    const auto before_gain=c->getTimeContext();
    const auto gain_writes=noos_boundary::writes;
    d->set_rx_gain(30,1);check(d->get_rx_gain(1)==30&&d->get_rx_gain(0)==20,"gain not per-channel");
    check(noos_boundary::writes==gain_writes+1,"RX gain rewrote unrelated RF settings");
    const auto after_gain=c->getTimeContext();
    check(after_gain.configuration_generation==before_gain.configuration_generation &&
          after_gain.rate_valid==before_gain.rate_valid,"RX gain disturbed time configuration");
    fails<std::invalid_argument>([&]{d->set_rx_gain(72,1);},"invalid gain for the current LO accepted");
    check(noos_boundary::writes==gain_writes+1,"invalid RX gain reached no-OS setter");
    noos_boundary::wrong_get="rx_gain";
    fails([&]{d->set_rx_gain(31,1);},"mismatched gain readback reported success");
    noos_boundary::wrong_get.clear();
    check(d->get_rx_gain(1)==31 && d->get_rx_gain(0)==20,"gain failure returned stale state or touched peer RX");
    check(c->getTimeContext().configuration_generation==before_gain.configuration_generation,
          "RX gain failure changed the time configuration");
    auto* tx_attenuation = queryU230TxAttenuationControl(*d);
    check(tx_attenuation, "missing per-channel TX attenuation control");
    const auto attenuation_before = c->getRfConfiguration();
    const auto attenuation_writes = noos_boundary::writes;
    const auto dac_source_before = regs[0x44a04418];
    check(tx_attenuation->setTxAttenuation(1, 60250) == 60250,
          "TX attenuation did not return the hardware value");
    const auto attenuation_after = c->getRfConfiguration();
    check(attenuation_after.tx_attenuation_mdB[1] == 60250 &&
          attenuation_after.tx_attenuation_mdB[0] == attenuation_before.tx_attenuation_mdB[0] &&
          attenuation_after.rx_gain_db == attenuation_before.rx_gain_db &&
          regs[0x44a04418] == dac_source_before && noos_boundary::writes == attenuation_writes + 1,
          "TX attenuation changed an unrelated hardware setting");
    fails<std::invalid_argument>([&]{tx_attenuation->setTxAttenuation(1, 60001);},
                                 "invalid TX attenuation step accepted");
    check(noos_boundary::writes == attenuation_writes + 1, "invalid attenuation reached no-OS setter");
    noos_boundary::wrong_get = "tx_atten";
    fails([&]{tx_attenuation->setTxAttenuation(1, 60000);}, "bad TX attenuation readback accepted");
    noos_boundary::wrong_get.clear();
    check(c->getTimeContext().configuration_generation == before_gain.configuration_generation,
          "attenuation changed the time configuration");
    auto signed_rf=c->getRfConfiguration();signed_rf.rx_gain_db[0]=-3;
    signed_rf.tx_attenuation_mdB[1]=60000; // Programming attenuation must NOT enable DMA.
    auto applied_rf=c->configureRf(signed_rf);
    check(!applied_rf.tx_enabled&&applied_rf.tx_attenuation_mdB[1]==60000&&regs[0x44a04418]==3,"attenuation config unmuted DAC or ignored requested value");
    signed_rf.tx_attenuation_mdB[1]=89750;c->configureRf(signed_rf);
    fails<std::range_error>([&]{d->get_tx_atten(1);},"fractional attenuation silently truncated");
    fails([&]{d->get_rx_gain(0);},"signed RX gain silently wrapped through unsigned legacy API");
    signed_rf=c->getRfConfiguration();signed_rf.tx_enabled=true;signed_rf.tx_attenuation_mdB[1]=60000;c->configureRf(signed_rf);
    check(d->get_tx_atten(1)==60&&c->getRfConfiguration().tx_attenuation_mdB[1]==60000,"legacy attenuation unit not dB");
    d->set_rx_freq(101000000ULL,0);
    check(d->get_rx_freq(0)==100999998ULL && d->get_rx_freq(1)==100999998ULL,
          "RFPLL rounding did not report the applied shared LO");
    auto before_writes=noos_boundary::writes;
    // Refuse hardware state inherited from another process even when this
    // control object's local streaming flags are clear.
    for(auto version:{2u,1u}) {
        regs[0x44a20000]=regs[0x44a20100]=version;
        for(auto address:{0x44a20008u,0x44a20064u,0x44a2000cu,0x44a20108u,0x44a20178u,0x44a2010cu}){
            regs[address]=address==0x44a20008?0x10:1;
            fails<U230StateError>([&]{d->set_rx_gain(10,0);},"busy/pending/error v1/v2 hardware allowed RF change");
            regs[address]=0;
        }
        regs[0x44a20008]=1; // A pending mailbox is not an idle acknowledgement.
        fails<U230StateError>([&]{d->set_rx_gain(10,0);},"pending RX mailbox allowed RF change");
        regs[0x44a20008]=0;
    }
    for(auto bank:{0x44a20000u,0x44a20100u}) {
        regs[bank]=99;
        fails<U230StateError>([&]{d->set_rx_gain(10,0);},"unknown stream ABI assumed idle for RF change");
        regs[bank]=2;
    }
    check(before_writes==noos_boundary::writes,"hardware busy touched RF setters");
    for(auto rate:{0.0,30720000.5,61440001.0,std::numeric_limits<double>::quiet_NaN(),std::numeric_limits<double>::infinity()})fails<std::invalid_argument>([&]{d->setSampleRate(rate);},"invalid rate accepted");
    fails<std::invalid_argument>([&]{d->set_rx_freq(2400000000ULL,2);},"channel 2 accepted");
    fails<std::invalid_argument>([&]{d->set_tx_freq(1,0);},"out-of-range TX LO accepted");
    fails<std::invalid_argument>([&]{d->set_tx_atten(90,0);},"invalid attenuation accepted");
    auto bad=c->getRfConfiguration();bad.tx_attenuation_mdB[0]=1;
    fails<std::invalid_argument>([&]{c->configureRf(bad);},"fractional attenuation step accepted");
    check(before_writes==noos_boundary::writes,"invalid arguments changed RF hardware");
    old=c->armTimeNextPps(2000);before_writes=noos_boundary::writes;
    fails([&]{d->set_rx_gain(10,0);},"armed RF tuning accepted");
    fails([&]{d->setSampleRate(61440000);},"armed rate change accepted");
    check(noos_boundary::writes==before_writes,"armed RF change touched no-OS");c->cancelTimeNextPps();
    // A readback mismatch must fault the controller, mute, invalidate time and
    // refuse later getter/cache success; recovery requires explicit init.
    noos_boundary::wrong_get="tx_lo_freq";
    fails([&]{d->set_tx_freq(2600000000ULL,1);},"LO readback mismatch accepted");
    check(noos_boundary::rf.tx_attenuation_mdB[0]==89750&&regs[0x44a04418]==3,"RF failure didn't mute");
    noos_boundary::wrong_get.clear();fails([&]{c->getRfConfiguration();},"fault returned stale RF cache");
    context=c->getTimeContext();check(!context.rate_valid&&context.configuration_generation>g,"RF failure retained valid old time");
    const auto inits=noos_boundary::initializations;
    fails<U230StateError>([&]{d->setSampleRate(61440000);},"rate setter masked RF failure");
    check(noos_boundary::initializations==inits,"rate setter reinitialized faulted device");
    // Recover explicitly, then inject a no-OS setter fault (not just a bad
    // readback). Neither failure may masquerade as successful cached tuning.
    c->initializeRf(init);c->setTimeNow(0);
    noos_boundary::fail_set="rx_lo_freq";
    fails([&]{d->set_rx_freq(2200000000ULL,0);},"no-OS setter failure swallowed");
    check(noos_boundary::rf.tx_attenuation_mdB[0]==89750&&regs[0x44a04418]==3,"setter failure didn't mute");
    check(!c->getTimeContext().rate_valid,"setter failure retained valid time");
    noos_boundary::fail_set.clear();
    c->initializeRf(init);c->setTimeNow(0);
    noos_boundary::wrong_get="rx_sampling_freq";
    fails([&]{c->getRfConfiguration();},"mismatched shared-rate getter accepted");
    noos_boundary::wrong_get.clear();
    check(!c->getTimeContext().rate_valid,"failed RF getter retained valid time");
    fails([&]{c->getRfConfiguration();},"failed RF getter retained ready controller");
    c->initializeRf(init);c->setTimeNow(0);
    regs[0x80000000+REG_TX_CLOCK_DATA_DELAY]^=1;
    const auto sweeps=noos_boundary::digital_sweeps;
    fails([&]{d->setSampleRate(30720000);},"changed LVDS delay accepted");
    check(noos_boundary::digital_sweeps==sweeps && regs[0x44a04418]==3 &&
          !c->getTimeContext().rate_valid,"LVDS delay mismatch did not fail closed");
    check(noos_boundary::missing_context==0,"fault-path mute lost no-OS context");
    check(opens==1,"capability opened another device");
    auto fresh=Device::makeDevice("U230_PCIE",std::to_string(400000+::getpid()));
    const auto initial=noos_boundary::initializations;
    fresh->setSampleRate(30720000);
    const auto writes=noos_boundary::writes;
    fresh->setSampleRate(30720000);
    check(noos_boundary::initializations==initial+1 && noos_boundary::writes==writes &&
          fresh->getSampleRate()==30720000 && !queryU230Capabilities(*fresh)->getRfConfiguration().tx_enabled,
          "first rate must initialize muted once, repeated rate must not reconfigure");
    std::cout<<"PASS U230 public capability, coherent ticks, no PPS, armed interlocks, timeout/cancel and source contract\n";
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}

#ifdef V3PCIE_CANCEL_CAPABILITY
extern "C" int fpga_ring_cancel_query(fpga_t*, unsigned, fpga_ring_cancel_req*) {
    errno=ENOTTY;return -1; // This boundary deliberately models the old driver.
}
extern "C" int fpga_ring_cancel_all(fpga_t*, unsigned, unsigned, unsigned, fpga_ring_cancel_req*) {
    errno=ENOTTY;return -1;
}
#endif
