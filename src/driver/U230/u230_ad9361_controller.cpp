#include "u230_ad9361_controller.hpp"
#include "u230_r1_rate.hpp"
#include "u230_rf_path.hpp"
#include "sdr/api/U230ControlDevice.hpp"
#include <algorithm>
#include <chrono>
#include <exception>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
extern "C" {
#include "ad9361.h"
#include "ad9361_api.h"
#include "u230_ad9361_defaults.h"
}
namespace sdr { namespace driver {
namespace {
constexpr uint32_t rx_base=0x44a00000, tx_base=0x44a04000, rf_base=0x44a10000;

// Match the no-OS internal RFPLL divider rounding and integer readback.
// The API encodes the returned LO on a 2 Hz grid after VCO division.
uint64_t expected_lo_readback(uint64_t lo_hz, const no_os_clk* reference)
{
    if (!reference || !reference->rate) throw std::runtime_error("U230 RFPLL reference clock is unavailable");
    const auto ref_hz = reference->rate;
    uint64_t vco = lo_hz;
    uint64_t divider = 1;
    while (vco <= MIN_VCO_FREQ_HZ) {
        vco *= 2;
        divider *= 2;
    }
    const auto integer = vco / ref_hz;
    const auto fractional = ((vco % ref_hz) * RFPLL_MODULUS + ref_hz / 2) / ref_hz;
    return ((integer * ref_hz + fractional * ref_hz / RFPLL_MODULUS) / divider) & ~uint64_t{1};
}

constexpr uint32_t min_sample_rate = 2083334;

bool sample_rate_matches(uint32_t requested, uint32_t actual)
{
    // The minimum FIR-bypass clock can read back one hertz lower after integer division.
    return actual == requested || (requested == min_sample_rate && actual == min_sample_rate - 1);
}

void validate(const api::U230Ad9361Options& o) {
    if(o.sample_rate_hz<min_sample_rate || o.sample_rate_hz>61440000)
        throw std::invalid_argument("U230 sample rate must be 2083334..61440000 Hz (FIR bypass)");
    if(o.reference_clk_hz<10000000 || o.reference_clk_hz>80000000)
        throw std::invalid_argument("U230 reference clock must be 10..80 MHz");
    if(o.bandwidth_hz<200000 || o.bandwidth_hz>56000000)
        throw std::invalid_argument("U230 RF bandwidth must be 200 kHz..56 MHz");
    if(o.rx_lo_hz<70000000 || o.rx_lo_hz>6000000000ULL || o.tx_lo_hz<47000000 || o.tx_lo_hz>6000000000ULL)
        throw std::invalid_argument("U230 LO out of AD9361 range");
    if(o.pn_observation_ms<100 || o.pn_observation_ms>60000)
        throw std::invalid_argument("U230 PN observation must be 100..60000 ms");
}
}
class u230_ad9361_controller::Impl {
public:
    explicit Impl(u230_register_io io): registers(io), context(std::move(io)) {}
    u230_register_io registers;
    ~Impl() {scoped_ad9361_context scope(&context); cleanup();}
    u230_noos_context context;
    ad9361_rf_phy* phy=nullptr;
    bool ready=false;
    bool r1_dma=false, r1_loop=false;
    bool r1_rx() const { return adc_init.num_channels == 2; }
    const char* stage="idle";
    api::U230Ad9361Report report{};
    struct axi_adc_init adc_init{"u230-ad9361-rx",rx_base,4};
    axi_dac_channel channels[4]{};
    struct axi_dac_init dac_init{"u230-ad9361-tx",tx_base,4,channels};
    void check(int32_t ret,const char* action) {
        if(ret<0 || !context.last_error().empty())
            throw std::runtime_error(std::string(action)+" ret="+std::to_string(ret)+
                                     (context.last_error().empty()?"":" transport="+context.last_error()));
    }
    uint32_t read(uint32_t address) {uint32_t v=0;check(context.axi_read(address,0,&v),"AXI read");return v;}
    void write(uint32_t address,uint32_t v) {check(context.axi_write(address,0,v),"AXI write");}
    uint8_t spi(uint16_t address) {
        uint8_t p[]={uint8_t(address>>8),uint8_t(address),0};
        check(context.spi_transfer(p,3),"SPI read"); return p[2];
    }
    void cleanup() noexcept {
        if (phy) {
            if (r1_dma) {
                try { mute_rf_tx(); }
                catch (const std::exception& e) { std::cerr<<"R1_MUTE_FAILED "<<e.what()<<'\n'; }
            }
            ad9361_remove(phy);
            phy=nullptr;
        }
        ready=false;
        r1_dma=false;
        r1_loop=false;
    }
    void board_preflight() {
        // Board sequencing continues while RESETB is low; require power/ref/hold.
        uint32_t status=0;
        for(unsigned n=0;n<500;++n) {
            status=read(rf_base+4);
            if(status&0x30) throw std::runtime_error("board startup/AXI fault status="+std::to_string(status));
            if((status&7)==7) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if((status&7)!=7) throw std::runtime_error("board power/refclock/hold not ready status="+std::to_string(status));
        // The U230 AXI AD9361 instance is the sync master (ID=0). Check
        // both read-only IDs before any no-OS read/modify/write. A stuck
        // low-order bit can pass the version check but alter the DAC route.
        const auto rx_id = read(rx_base+4);
        const auto tx_id = read(tx_base+4);
        if (rx_id || tx_id)
            throw std::runtime_error("AXI AD9361 readback failed: expected RX/TX core ID 0, got "+
                                     std::to_string(rx_id)+"/"+std::to_string(tx_id));
        check(context.gpio_set_direction(0,true,true),"release AD9361 RESETB");
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        status=read(rf_base+4);
        if((status&0x3f)!=0xf) throw std::runtime_error("board RESETB not released status="+std::to_string(status));
        report.product_id=spi(REG_PRODUCT_ID);
        if((report.product_id&PRODUCT_ID_MASK)!=PRODUCT_ID_9361)
            throw std::runtime_error("unexpected AD9361 product ID="+std::to_string(report.product_id));
        report.rx_core_version=read(rx_base);report.tx_core_version=read(tx_base);
        if((report.rx_core_version>>16)<8 || (report.tx_core_version>>16)<8)
            throw std::runtime_error("AXI AD9361 core version unsupported");
    }
    void check_ready(bool single=false) {
        report.rx_pll=spi(0x247);report.tx_pll=spi(0x287);
        if(!(report.rx_pll&2) || !(report.tx_pll&2)) throw std::runtime_error("RFPLL not locked");
        const auto port=spi(REG_PARALLEL_PORT_CONF_3);
        const bool rx_single=(read(rx_base+0x44)&AXI_ADC_R1_MODE)!=0;
        const bool tx_single=(read(tx_base+0x48)&(1u<<5))!=0;
        if(bool(phy->pdata->rx2tx2)==single || !(port&LVDS_MODE) ||
           (port&(SINGLE_DATA_RATE|SINGLE_PORT_MODE)) || rx_single!=single || tx_single!=single)
            throw std::runtime_error("AD9361/AXI LVDS DDR mode mismatch");
        if(single) {
            uint32_t attenuation=0;
            check(ad9361_get_tx_attenuation(phy,TX1,&attenuation),"read TX1 mute");
            const auto expected = r1_dma ? AXI_DAC_DATA_SEL_DMA : AXI_DAC_DATA_SEL_ZERO;
            const auto i_source=read(tx_base+0x418), q_source=read(tx_base+0x458);
            const bool loop=(spi(REG_OBSERVE_CONFIG) & DATA_PORT_LOOP_TEST_ENABLE)!=0;
            if (((!r1_dma || r1_loop) && attenuation!=89750) ||
                i_source!=expected || q_source!=expected || loop!=r1_loop)
                throw std::runtime_error("unexpected R1 TX1 route or attenuation: mdB="+
                    std::to_string(attenuation)+" I="+std::to_string(i_source)+
                    " Q="+std::to_string(q_source)+" expected="+std::to_string(expected)+
                    " loop="+std::to_string(loop)+" expected_loop="+std::to_string(r1_loop));
            const auto rx=spi(REG_RX_ENABLE_FILTER_CTRL)>>6;
            const auto tx=spi(REG_TX_ENABLE_FILTER_CTRL)>>6;
            const auto rate=read(tx_base+0x4c)&0xff;
            std::cout<<"U230_R1_MODE rx_mask="<<rx<<" tx_mask="<<tx
                     <<" adc_r1="<<rx_single<<" dac_r1="<<tx_single<<" dac_rate="<<rate<<'\n';
            if(rx!=1 || tx!=1 || rate!=1)
                throw std::runtime_error("expected physical RX1/TX1 and DAC rate 1");
        }
        report.rx_core_status=read(rx_base+0x5c);report.tx_core_status=read(tx_base+0x5c);
        if((read(rx_base+0x40)&3)!=3 || (read(tx_base+0x40)&3)!=3 ||
           !(report.rx_core_status&1) || !(report.tx_core_status&1))
            throw std::runtime_error("AXI RX/TX reset/status not ready");
    }
    // Compare recovered clocks against a PN-tested 2R2T reference on
    // this board. PCIe user_clk is nominally 125 MHz, not a frequency standard.
    uint32_t link_reference=0;
    uint8_t native_rx_delay=0, native_tx_delay=0, fast_rx_delay=0, fast_tx_delay=0;
    static bool near_hz(uint32_t readback, uint32_t nominal, uint32_t tolerance=2) {
        return readback > nominal ? readback-nominal <= tolerance : nominal-readback <= tolerance;
    }
    uint32_t measure_link(const char* phase) {
        std::array<uint32_t,7> counts{};
        for(auto& count:counts) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            count=read(rx_base+AXI_ADC_REG_CLK_FREQ);
        }
        std::sort(counts.begin(),counts.end());
        const auto median=counts[counts.size()/2];
        std::cout<<"U230_LINK_CLOCK phase="<<phase<<" min="<<counts.front()
                 <<" median="<<median<<" max="<<counts.back()<<'\n';
        if(!median || counts.back()-counts.front()>median/500)
            throw std::runtime_error("unstable LVDS clock counter");
        return median;
    }
    void verify_link_clock(uint32_t sample_hz) {
        const auto count=measure_link(sample_hz<=u230::native_max_hz?"single":"double");
        const auto expected=uint32_t((uint64_t(link_reference)*sample_hz+u230::r1_max_hz/2)/u230::r1_max_hz);
        if(!link_reference || !near_hz(count,expected,expected/1000))
            throw std::runtime_error("1R1T LVDS ratio to 2R2T reference differs by >0.1%");
    }
    void probe_double_rate(uint8_t rx_delay,uint8_t tx_delay, uint32_t hz = u230::r1_max_hz, uint32_t check_ms = 0) {
        const auto plan = u230::r1_clock_plan(hz);
        stage="1R1T 2x clock preflight";
        const auto rx=spi(REG_RX_ENABLE_FILTER_CTRL);
        const auto tx=spi(REG_TX_ENABLE_FILTER_CTRL);
        std::array<uint32_t,6> r{},t{};
        check(ad9361_get_trx_clock_chain(phy,r.data(),t.data()),"read base clock chain");
        std::cout<<"U230_R1_BASE rx=0x"<<std::hex<<unsigned(rx)<<" tx=0x"<<unsigned(tx)
                 <<std::dec<<" adc="<<r[1]<<" dac="<<t[1]<<'\n';
        if(!plan.bypass || rx!=0x5c || tx!=0x58 || !near_hz(r[1],plan.rx[1],6) ||
           !near_hz(t[1],plan.tx[1],4) || !near_hz(r[5],plan.rx[5]) || !near_hz(t[5],plan.tx[5]))
            throw std::runtime_error("unsupported 1R1T half-band profile");
        // Keep the converter clocks, FIR bypass and analog bandwidth.
        // RX /8 -> /4, TX x4 -> x2. The preceding 2R2T PN run used the
        // same 245.76 MHz interface, so reuse its measured tap pair.
        const uint8_t fast_rx=rx & ~RHB2_EN;
        const uint8_t fast_tx=tx & ~THB2_EN;
        stage="1R1T 2x switch";
        if((spi(REG_STATE)&ENSM_STATE(~0))!=ENSM_STATE_FDD)
            throw std::runtime_error("expected FDD before 2x probe");
        ad9361_ensm_force_state(phy,ENSM_STATE_ALERT);
        if((spi(REG_STATE)&ENSM_STATE(~0))!=ENSM_STATE_ALERT)
            throw std::runtime_error("failed to enter ALERT before 2x switch");
        check(ad9361_spi_write(phy->spi,REG_RX_CLOCK_DATA_DELAY,rx_delay),"RX taps");
        check(ad9361_spi_write(phy->spi,REG_TX_CLOCK_DATA_DELAY,tx_delay),"TX taps");
        check(ad9361_spi_write(phy->spi,REG_TX_ENABLE_FILTER_CTRL,fast_tx),"TX HB2 bypass");
        check(ad9361_spi_write(phy->spi,REG_RX_ENABLE_FILTER_CTRL,fast_rx),"RX HB2 bypass");
        ad9361_ensm_restore_prev_state(phy);
        const auto verify=[&] {
            if(spi(REG_RX_ENABLE_FILTER_CTRL)!=fast_rx || spi(REG_TX_ENABLE_FILTER_CTRL)!=fast_tx ||
               spi(REG_RX_CLOCK_DATA_DELAY)!=rx_delay || spi(REG_TX_CLOCK_DATA_DELAY)!=tx_delay)
                throw std::runtime_error("1R1T 2x filter or delay readback mismatch");
            verify_link_clock(hz);
            if((spi(REG_STATE)&ENSM_STATE(~0))!=ENSM_STATE_FDD)
                throw std::runtime_error("2x probe did not return to FDD");
            std::cout<<"U230_R1_FAST rx=0x"<<std::hex<<unsigned(fast_rx)
                     <<" tx=0x"<<unsigned(fast_tx)<<" rx_delay=0x"<<unsigned(rx_delay)
                     <<" tx_delay=0x"<<unsigned(tx_delay)<<std::dec<<'\n';
            check_ready(true);
        };
        verify();
        report.rx_delay=rx_delay;
        report.tx_delay=tx_delay;
        report.sample_rate_hz=report.tx_sample_rate_hz=hz;
        stage="R1 high-rate RX PN";
        observe(false,check_ms ? check_ms : report.observation_ms);
        stage="R1 high-rate TX PN";
        observe(true,check_ms ? check_ms : report.observation_ms);
        stage="R1 high-rate final check";
        verify();
    }
    void observe(bool tx,uint32_t milliseconds) {
        const unsigned lanes=adc_init.num_channels;
        const char* label=lanes==2 ? " I0/Q0=" : " I0/Q0/I1/Q1=";
        const auto saved_loop=phy->bist_loopback_mode;
        const auto saved_prbs=phy->bist_prbs_mode;
        const auto saved_bist=phy->bist_config;
        std::array<uint32_t,4> ctrl{},pn{},dsel{},corr{};
        // Finish saving before changing the test configuration.
        for(unsigned c=0;c<lanes;++c) {
            ctrl[c]=read(rx_base+0x400+c*0x40);pn[c]=read(rx_base+0x418+c*0x40);
            dsel[c]=read(tx_base+0x418+c*0x40);corr[c]=read(tx_base+0x414+c*0x40);
        }
        auto restore=[&] {
            check(ad9361_bist_loopback(phy,saved_loop),"restore loopback");
            check(ad9361_bist_prbs(phy,saved_prbs),"restore PRBS");
            check(ad9361_spi_write(phy->spi,REG_BIST_CONFIG,saved_bist),"restore BIST config");
            phy->bist_config=saved_bist;
            for(unsigned c=0;c<lanes;++c) {
                write(rx_base+0x400+c*0x40,ctrl[c]);write(rx_base+0x418+c*0x40,pn[c]);
                write(tx_base+0x418+c*0x40,dsel[c]);write(tx_base+0x414+c*0x40,corr[c]);
            }
            write(tx_base+0x44,1);
        };
        // Error latch is checked before entry; restoration must also be attempted after errors.
        try {
            check(ad9361_bist_prbs(phy,tx?BIST_DISABLE:BIST_INJ_RX),"set PRBS");
            check(ad9361_bist_loopback(phy,tx?1:0),"set loopback");
            for(unsigned c=0;c<lanes;++c) {
                write(rx_base+0x400+c*0x40,AXI_ADC_FORMAT_SIGNEXT|AXI_ADC_FORMAT_ENABLE|AXI_ADC_ENABLE|AXI_ADC_IQCOR_ENB);
                check(axi_adc_set_pnsel(phy->rx_adc,c,tx?AXI_ADC_PN_CUSTOM:AXI_ADC_PN9),"set PN monitor");
                if(tx) {write(tx_base+0x418+c*0x40,9);write(tx_base+0x414+c*0x40,0);}
            }
            if(tx) write(tx_base+0x44,1);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            // A mismatched sequence must trip each checker before zero-error observation.
            // This core selects the DAC/custom checker only for value 9; all
            // other values use its AD9361 BIST checker (PN23A is not a third source).
            // This rejects a disabled or stuck-at-zero PN status path.
            auto& negative=tx?report.tx_pn_negative_status:report.rx_pn_negative_status;
            for(unsigned c=0;c<lanes;++c) {
                check(axi_adc_set_pnsel(phy->rx_adc,c,tx?AXI_ADC_PN9:AXI_ADC_PN_CUSTOM),"negative PN select");
                write(rx_base+0x404+c*0x40,AXI_ADC_PN_ERR|AXI_ADC_PN_OOS);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                negative[c]=read(rx_base+0x404+c*0x40);
                if(!(negative[c]&(AXI_ADC_PN_ERR|AXI_ADC_PN_OOS)))
                    throw std::runtime_error("PN checker did not detect mismatched sequence on component "+std::to_string(c));
                check(axi_adc_set_pnsel(phy->rx_adc,c,tx?AXI_ADC_PN_CUSTOM:AXI_ADC_PN9),"restore correct PN select");
            }
            std::cout<<(tx?"TX":"RX")<<"_PN_NEGATIVE"<<label;
            for(unsigned c=0;c<lanes;++c) std::cout<<" 0x"<<std::hex<<negative[c];
            std::cout<<std::dec<<'\n';
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            for(unsigned c=0;c<lanes;++c) write(rx_base+0x404+c*0x40,AXI_ADC_PN_ERR|AXI_ADC_PN_OOS);
            auto& result=tx?report.tx_pn_status:report.rx_pn_status; result.fill(0);
            uint32_t elapsed=0;
            while(elapsed<milliseconds) {
                const uint32_t interval=std::min(100u,milliseconds-elapsed);
                std::this_thread::sleep_for(std::chrono::milliseconds(interval));elapsed+=interval;
                if(!(read(rx_base+0x5c)&1)) throw std::runtime_error("RX link lost ready during PN observation");
                for(unsigned c=0;c<lanes;++c) result[c]|=read(rx_base+0x404+c*0x40);
            }
            std::cout<<(tx?"TX":"RX")<<"_PN ms="<<milliseconds<<label;
            for(unsigned c=0;c<lanes;++c) std::cout<<" 0x"<<std::hex<<result[c];
            std::cout<<std::dec<<'\n';
            bool pn_fault=false;
            for(auto v:result) pn_fault |= (v&(AXI_ADC_PN_ERR|AXI_ADC_PN_OOS))!=0;
            if(pn_fault && tx) {
                std::array<uint32_t,6> rx_clocks{},tx_clocks{};
                const auto clocks=ad9361_get_trx_clock_chain(phy,rx_clocks.data(),tx_clocks.data());
                std::cerr<<"U230_PN_DIAG direction=TX rate="<<report.sample_rate_hz
                         <<" rx_delay=0x"<<std::hex<<unsigned(spi(REG_RX_CLOCK_DATA_DELAY))
                         <<" tx_delay=0x"<<unsigned(spi(REG_TX_CLOCK_DATA_DELAY))
                         <<" observe=0x"<<unsigned(spi(REG_OBSERVE_CONFIG))
                         <<" bist=0x"<<unsigned(spi(REG_BIST_CONFIG))<<std::dec
                         <<" clocks_rc="<<clocks<<" rx_clocks=";
                for(auto v:rx_clocks) std::cerr<<v<<',';
                std::cerr<<" tx_clocks=";
                for(auto v:tx_clocks) std::cerr<<v<<',';
                std::cerr<<'\n';
                for(unsigned c=0;c<lanes;++c)
                    std::cerr<<"U230_PN_LANE index="<<c<<" status=0x"<<std::hex<<result[c]
                             <<" adc_ctrl=0x"<<read(rx_base+0x400+c*0x40)
                             <<" adc_pn=0x"<<read(rx_base+0x418+c*0x40)
                             <<" dac_ctrl6=0x"<<read(tx_base+0x414+c*0x40)
                             <<" dac_select=0x"<<read(tx_base+0x418+c*0x40)<<std::dec<<'\n';
                // Diagnose a marginal TX LVDS window only on failure. The DAC
                // remains at its muted BIST source; sweep each clock/data
                // phase at the requested sample rate and restore the delay.
                const auto saved_delay=spi(REG_TX_CLOCK_DATA_DELAY);
                std::array<std::array<uint16_t,4>,16> pass{};
                const auto restore_delay=[&] {
                    ad9361_ensm_force_state(phy,ENSM_STATE_ALERT);
                    check(ad9361_spi_write(phy->spi,REG_TX_CLOCK_DATA_DELAY,saved_delay),
                          "restore diagnostic TX delay");
                    ad9361_ensm_force_state(phy,ENSM_STATE_FDD);
                };
                try {
                    for(unsigned clock=0;clock<16;++clock) {
                        ad9361_ensm_force_state(phy,ENSM_STATE_ALERT);
                        check(ad9361_spi_write(phy->spi,REG_TX_CLOCK_DATA_DELAY,
                              FB_CLK_DELAY(clock)|TX_DATA_DELAY(0)),"diagnostic TX delay");
                        ad9361_ensm_force_state(phy,ENSM_STATE_FDD);
                        for(unsigned data=0;data<16;++data) {
                            if(data) check(ad9361_spi_write(phy->spi,REG_TX_CLOCK_DATA_DELAY,
                                       FB_CLK_DELAY(clock)|TX_DATA_DELAY(data)),"diagnostic TX delay");
                            for(unsigned c=0;c<lanes;++c) write(rx_base+0x404+c*0x40,AXI_ADC_PN_ERR|AXI_ADC_PN_OOS);
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                            for(unsigned c=0;c<lanes;++c)
                                if(!(read(rx_base+0x404+c*0x40)&(AXI_ADC_PN_ERR|AXI_ADC_PN_OOS)))
                                    pass[clock][c]|=uint16_t(1u<<data);
                        }
                    }
                } catch(...) {
                    try {restore_delay();} catch(...) {}
                    throw;
                }
                restore_delay();
                for(unsigned clock=0;clock<16;++clock) {
                    std::cerr<<"U230_TX_DELAY_SWEEP clock="<<clock;
                    for(unsigned c=0;c<lanes;++c) std::cerr<<" lane"<<c<<"=0x"<<std::hex<<pass[clock][c]<<std::dec;
                    std::cerr<<'\n';
                }
            }
            if(pn_fault) throw std::runtime_error("PN_ERR/PN_OOS observed");
        } catch(...) {
            auto original=std::current_exception();
            const auto transport_error=context.last_error();context.clear_error();
            try {restore();} catch(const std::exception& e) {
                throw std::runtime_error(std::string("PN observation failed; restore also failed: ")+e.what()+" prior transport="+transport_error);
            }
            std::rethrow_exception(original);
        }
        restore();
    }
    void mute_tx() {
        // Call even after a prior configure failure, while phy still exists.
        if(!phy) throw std::runtime_error("initialize AD9361 before muting RF TX");
        check(ad9361_set_tx_attenuation(phy,TX1,89750),"mute TX1");
        if (!r1_rx()) check(ad9361_set_tx_attenuation(phy,TX2,89750),"mute TX2");
        check(axi_dac_set_datasel(phy->tx_dac,-1,AXI_DAC_DATA_SEL_ZERO),"mute DAC source");
        if (r1_rx()) {
            // no-OS only owns I0/Q0 in R1. Quiesce the unused lanes too.
            for (unsigned c=0;c<4;++c) write(tx_base+0x418+c*0x40,AXI_DAC_DATA_SEL_ZERO);
            write(tx_base+0x44,1);
            check(ad9361_bist_loopback(phy,0),"disable R1 digital loopback");
            r1_dma=false;
            r1_loop=false;
        }
        for(unsigned c=0;c<(r1_rx()?1u:2u);++c) {
            uint32_t attenuation=0;
            check(ad9361_get_tx_attenuation(phy,c,&attenuation),"mute attenuation readback");
            if(attenuation!=89750) throw std::runtime_error("mute attenuation readback mismatch");
        }
        for(unsigned c=0;c<4;++c)
            if(read(tx_base+0x418+c*0x40)!=AXI_DAC_DATA_SEL_ZERO)
                throw std::runtime_error("mute DAC source readback mismatch");
    }
    void enable_r1_tx(api::U230R1Route route) {
        if (!ready || !phy || !r1_rx() || r1_dma)
            throw api::U230StateError("R1 route selection requires a muted, calibrated device");
        const bool loop = route==api::U230R1Route::DigitalLoopback;
        if (!loop && route!=api::U230R1Route::Radio)
            throw std::invalid_argument("invalid R1 TX route");
        scoped_ad9361_context scope(&context);
        context.clear_error();
        try {
            check_ready(true);
            if (spi(REG_BIST_CONFIG)!=0) throw std::runtime_error("R1 BIST still enabled");
            if (loop) check(ad9361_bist_loopback(phy,1),"enable R1 TX to RX loopback");
            if ((spi(REG_OBSERVE_CONFIG)&0x81)!=(loop ? DATA_PORT_LOOP_TEST_ENABLE : 0))
                throw std::runtime_error("R1 loopback readback mismatch");
            // Change only I0/Q0; keep the unused DAC lanes at zero.
            for(unsigned c=0;c<2;++c) {
                write(tx_base+0x414+c*0x40,0);
                write(tx_base+0x418+c*0x40,AXI_DAC_DATA_SEL_DMA);
            }
            write(tx_base+0x44,1);
            r1_dma=true;
            r1_loop=loop;
            check_ready(true);
            if (read_rf_configuration().tx_attenuation_mdB[0]!=89750)
                throw std::runtime_error("R1 route must start at maximum attenuation");
        } catch (...) {
            context.clear_error();
            try { mute_tx(); } catch(const std::exception& e) {
                std::cerr<<"R1_MUTE_FAILED "<<e.what()<<'\n';
            }
            ready=false;
            throw;
        }
    }
    void mute_rf_tx() {
        scoped_ad9361_context scope(&context);
        context.clear_error();
        mute_tx();
    }
    api::U230RfStreamReport configure_rf_stream(const api::U230RfStreamOptions& o) {
        // No hardware side effects for invalid arguments / missing init.
        if(o.rx_port>2 || o.tx_port>1)
            throw std::invalid_argument("RF ports: RX balanced A/B/C=0..2, TX A/B=0..1");
        for(unsigned c=0;c<2;++c) {
            if(o.rx_gain_db[c]<-3 || o.rx_gain_db[c]>77)
                throw std::invalid_argument("manual RX gain outside -3..77 dB (actual range depends on LO)");
            if(o.tx_attenuation_mdB[c]>89750 || o.tx_attenuation_mdB[c]%250)
                throw std::invalid_argument("TX attenuation must be 0..89750 mdB, 250 mdB steps");
        }
        if (r1_rx()) throw std::invalid_argument("R1 RX does not support duplex RF configuration");
        if(!ready || !phy) throw std::runtime_error("initialize AD9361 before configuring RF stream");
        scoped_ad9361_context scope(&context);
        context.clear_error();
        try {
            mute_tx();
            check(ad9361_bist_prbs(phy,BIST_DISABLE),"disable RF BIST");
            check(ad9361_bist_loopback(phy,0),"disable digital loopback");
            check(ad9361_set_rx_rf_port_input(phy,o.rx_port),"RX RF port");
            check(ad9361_set_tx_rf_port_output(phy,o.tx_port),"TX RF port");
            for(unsigned c=0;c<2;++c) {
                check(ad9361_set_rx_gain_control_mode(phy,c,RF_GAIN_MGC),"manual RX gain mode");
                check(ad9361_set_rx_rf_gain(phy,c,o.rx_gain_db[c]),"manual RX gain");
            }
            check(ad9361_set_en_state_machine_mode(phy,ENSM_MODE_FDD),"RF FDD mode");
            configure_u230_rf_data_path(registers,o.tx_enable);
            // Attenuation is lowered only after all data-path configuration reads pass.
            for(unsigned c=0;c<2;++c)
                check(ad9361_set_tx_attenuation(phy,c,o.tx_enable ? o.tx_attenuation_mdB[c] : 89750),"RF TX attenuation");
            api::U230RfStreamReport result;
            check(ad9361_get_rx_lo_freq(phy,&result.rx_lo_hz),"RF RX LO readback");
            check(ad9361_get_tx_lo_freq(phy,&result.tx_lo_hz),"RF TX LO readback");
            check(ad9361_get_rx_rf_bandwidth(phy,&result.rx_bandwidth_hz),"RF RX bandwidth readback");
            check(ad9361_get_tx_rf_bandwidth(phy,&result.tx_bandwidth_hz),"RF TX bandwidth readback");
            check(ad9361_get_rx_rf_port_input(phy,&result.rx_port),"RX port readback");
            check(ad9361_get_tx_rf_port_output(phy,&result.tx_port),"TX port readback");
            uint32_t mode=0;
            check(ad9361_get_en_state_machine_mode(phy,&mode),"ENSM readback");
            result.ensm_mode=mode;
            if(result.rx_port!=o.rx_port || result.tx_port!=o.tx_port || mode!=ENSM_MODE_FDD)
                throw std::runtime_error("RF port/ENSM readback mismatch");
            for(unsigned c=0;c<2;++c) {
                check(ad9361_get_rx_rf_gain(phy,c,&result.rx_gain_db[c]),"RX gain readback");
                check(ad9361_get_tx_attenuation(phy,c,&result.tx_attenuation_mdB[c]),"TX attenuation readback");
                if(result.rx_gain_db[c]!=o.rx_gain_db[c] ||
                   result.tx_attenuation_mdB[c]!=(o.tx_enable ? o.tx_attenuation_mdB[c] : 89750))
                    throw std::runtime_error("RF gain/attenuation readback mismatch");
            }
            result.tx_enabled=o.tx_enable;
            return result;
        }catch(...) {
            const auto original=std::current_exception();
            // A partial configuration cannot be advertised as a ready RF session.
            context.clear_error();
            try { mute_tx(); } catch(const std::exception& e) {
                std::cerr<<"RF_MUTE_FAILED "<<e.what()<<'\n';
            }
            ready=false;
            std::rethrow_exception(original);
        }
    }
    int32_t set_rx_gain(size_t channel, int32_t gain_db) {
        if (!ready || !phy) throw std::runtime_error("initialize AD9361 before RX gain control");
        if (r1_rx() && channel != 0) throw std::invalid_argument("R1 RX only supports channel 0");
        if ((!phy->pdata->rx2tx2 && !r1_rx()) || phy->pdata->split_gt)
            throw std::runtime_error("U230 online RX gain requires the full gain table");
        scoped_ad9361_context scope(&context);
        context.clear_error();
        uint64_t lo = 0;
        check(ad9361_get_rx_lo_freq(phy, &lo), "RX gain table LO readback");
        const int32_t minimum = lo <= 1300000000ULL ? -1 : -3;
        const int32_t maximum = lo <= 1300000000ULL ? 73 : lo <= 4000000000ULL ? 71 : 62;
        if (gain_db < minimum || gain_db > maximum)
            throw std::invalid_argument("U230 RX gain out of range for current LO");

        // no-OS checks that this RX is already in MGC and writes only its
        // full-table index. Do not force a mode, retune, or mute TX on failure.
        const auto rx = static_cast<uint8_t>(channel);
        check(ad9361_set_rx_rf_gain(phy, rx, gain_db), "set U230 RX gain");
        int32_t applied = 0;
        check(ad9361_get_rx_rf_gain(phy, rx, &applied), "U230 RX gain readback");
        if (applied != gain_db) throw std::runtime_error("U230 RX gain readback mismatch");
        return applied;
    }

    uint32_t set_tx_attenuation(size_t channel, uint32_t attenuation_mdB) {
        if (r1_rx() && (channel!=0 || !r1_dma || r1_loop))
            throw std::invalid_argument("R1 TX gain requires TX1 with explicit RF route");
        if (!ready || !phy) throw std::runtime_error("initialize AD9361 before TX attenuation control");
        if ((!phy->pdata->rx2tx2 && !r1_rx()) || phy->pdata->update_tx_gain_via_alert)
            throw std::runtime_error("U230 online TX attenuation requires immediate updates");
        if (attenuation_mdB > 89750 || attenuation_mdB % 250)
            throw std::invalid_argument("U230 attenuation requires 0..89750 mdB in 250 mdB steps");
        scoped_ad9361_context scope(&context);
        context.clear_error();
        const auto tx = static_cast<uint8_t>(channel);
        check(ad9361_set_tx_attenuation(phy, tx, attenuation_mdB), "set U230 TX attenuation");
        uint32_t applied = 0;
        check(ad9361_get_tx_attenuation(phy, tx, &applied), "U230 TX attenuation readback");
        if (applied != attenuation_mdB)
            throw std::runtime_error("U230 TX attenuation readback mismatch");
        return applied;
    }
    api::U230RfConfiguration read_rf_configuration() {
        if(!ready || !phy) throw std::runtime_error("initialize AD9361 before RF control");
        scoped_ad9361_context scope(&context);
        context.clear_error();
        api::U230RfConfiguration value;
        uint32_t tx_rate=0;
        check(ad9361_get_rx_sampling_freq(phy,&value.sample_rate_hz),"RX rate readback");
        check(ad9361_get_tx_sampling_freq(phy,&tx_rate),"TX rate readback");
        if(value.sample_rate_hz!=tx_rate) throw std::runtime_error("RX/TX shared sample rate mismatch");
        if (r1_rx()) {
            // no-OS can retain the pre-bypass parent rates. Verify the
            // actual filter settings before interpreting either readback.
            const auto plan = u230::r1_clock_plan(report.sample_rate_hz);
            if (spi(REG_RX_ENABLE_FILTER_CTRL)!=plan.rx_filter ||
                spi(REG_TX_ENABLE_FILTER_CTRL)!=plan.tx_filter ||
                (!near_hz(value.sample_rate_hz,plan.rx[5]) && !near_hz(value.sample_rate_hz,report.sample_rate_hz)))
                throw std::runtime_error("U230 R1 clock profile changed");
            value.sample_rate_hz=report.sample_rate_hz;
        }
        check(ad9361_get_rx_lo_freq(phy,&value.rx_lo_hz),"RX LO readback");
        check(ad9361_get_tx_lo_freq(phy,&value.tx_lo_hz),"TX LO readback");
        check(ad9361_get_rx_rf_bandwidth(phy,&value.rx_bandwidth_hz),"RX bandwidth readback");
        check(ad9361_get_tx_rf_bandwidth(phy,&value.tx_bandwidth_hz),"TX bandwidth readback");
        check(ad9361_get_rx_rf_port_input(phy,&value.rx_port),"RX port readback");
        check(ad9361_get_tx_rf_port_output(phy,&value.tx_port),"TX port readback");
        const auto source=read(tx_base+0x418);
        if(source!=AXI_DAC_DATA_SEL_ZERO && source!=AXI_DAC_DATA_SEL_DMA)
            throw std::runtime_error("RF DAC source is neither zero nor DMA");
        value.tx_enabled=source==AXI_DAC_DATA_SEL_DMA;
        for(unsigned c=0;c<4;++c)
            if(read(tx_base+0x418+c*0x40)!=(r1_rx() && c>=2 ? AXI_DAC_DATA_SEL_ZERO : source))
                throw std::runtime_error("RF DAC lane source mismatch");
        for(unsigned c=0;c<(r1_rx()?1u:2u);++c) {
            check(ad9361_get_rx_rf_gain(phy,c,&value.rx_gain_db[c]),"RX gain readback");
            check(ad9361_get_tx_attenuation(phy,c,&value.tx_attenuation_mdB[c]),"TX attenuation readback");
        }
        if (r1_rx() && (value.tx_enabled!=r1_dma ||
                        bool(spi(REG_OBSERVE_CONFIG)&DATA_PORT_LOOP_TEST_ENABLE)!=r1_loop ||
                        ((!r1_dma || r1_loop) && value.tx_attenuation_mdB[0]!=89750)))
            throw std::runtime_error("R1 TX route or mute lost");
        return value;
    }
    api::U230RfConfiguration tune_rf(const api::U230RfConfiguration& requested, bool settled = false) {
        api::U230Ad9361Options validation;
        validation.sample_rate_hz = requested.sample_rate_hz == min_sample_rate - 1 ?
            min_sample_rate : requested.sample_rate_hz;
        if (r1_rx()) {
            if (requested.tx_enabled != r1_dma)
                throw std::invalid_argument("R1 requires an unchanged DAC route");
            validation.sample_rate_hz = u230::r1_clock_plan(requested.sample_rate_hz).rx[5];
        }
        validation.rx_lo_hz = requested.rx_lo_hz;
        validation.tx_lo_hz = requested.tx_lo_hz;
        validation.bandwidth_hz = requested.rx_bandwidth_hz;
        validate(validation);
        validation.bandwidth_hz = requested.tx_bandwidth_hz;
        validate(validation);
        if ((requested.rx_lo_hz | requested.tx_lo_hz) & 1)
            throw std::invalid_argument("U230 no-OS LO uses integer 2 Hz steps");

        scoped_ad9361_context scope(&context);
        const auto before = read_rf_configuration();
        if (requested.rx_port != before.rx_port || requested.tx_port != before.tx_port ||
            requested.tx_enabled != before.tx_enabled || requested.rx_gain_db != before.rx_gain_db ||
            requested.tx_attenuation_mdB != before.tx_attenuation_mdB)
            throw api::U230StateError("use the dedicated level setters while streaming and configure RF paths while idle");

        const auto rx_lo = requested.rx_lo_hz == before.rx_lo_hz ? before.rx_lo_hz :
            expected_lo_readback(requested.rx_lo_hz, phy->clks[RX_REFCLK]);
        const auto tx_lo = requested.tx_lo_hz == before.tx_lo_hz ? before.tx_lo_hz :
            expected_lo_readback(requested.tx_lo_hz, phy->clks[TX_REFCLK]);
        const auto rx_gain_band = [](uint64_t hz) { return hz <= 1300000000ULL ? 0 : hz <= 4000000000ULL ? 1 : 2; };
        const bool new_gain_band = rx_gain_band(rx_lo) != rx_gain_band(before.rx_lo_hz);
        const auto calibrated_tx_lo = phy->last_tx_quad_cal_freq;
        const auto tx_delta = tx_lo > calibrated_tx_lo ? tx_lo - calibrated_tx_lo : calibrated_tx_lo - tx_lo;
        if (r1_rx() && (((!r1_dma || r1_loop) && tx_lo != before.tx_lo_hz) || requested.rx_bandwidth_hz != before.rx_bandwidth_hz ||
                        requested.tx_bandwidth_hz != before.tx_bandwidth_hz))
            throw std::invalid_argument("R1 bandwidth is fixed and TX tuning requires the RF route");
        if (r1_rx() && requested.sample_rate_hz != before.sample_rate_hz && settled) {
            if (rx_lo != before.rx_lo_hz || tx_lo != before.tx_lo_hz)
                throw std::invalid_argument("set the R1 rate and tune the LO separately");
            return switch_r1_rate(requested);
        }
        if (!sample_rate_matches(r1_rx() ? requested.sample_rate_hz : validation.sample_rate_hz, before.sample_rate_hz) ||
            requested.rx_bandwidth_hz != before.rx_bandwidth_hz ||
            requested.tx_bandwidth_hz != before.tx_bandwidth_hz ||
            (new_gain_band && !settled) ||
            (!settled && tx_lo != before.tx_lo_hz && phy->auto_cal_en && tx_delta > phy->cal_threshold_freq))
            throw u230_rf_reconfigure_required("U230 clock or RF calibration requires settled streamers");

        if (rx_lo != before.rx_lo_hz)
            check(ad9361_set_rx_lo_freq(phy, requested.rx_lo_hz), "online RX LO");
        if (tx_lo != before.tx_lo_hz)
            check(ad9361_set_tx_lo_freq(phy, requested.tx_lo_hz), "online TX LO");
        // R1 cannot use the duplex reinitialization path: it would undo the
        // HB2 bypass. A table change is performed only after RX has settled.
        if (r1_rx() && new_gain_band) {
            const auto& table = phy->gt_info[ad9361_gt(phy)];
            const int32_t minimum = table.abs_gain_tbl[0];
            const int32_t maximum = table.abs_gain_tbl[table.max_index - 1];
            set_rx_gain(0, std::clamp(before.rx_gain_db[0], minimum, maximum));
        }
        check_ready(r1_rx());
        const auto actual = read_rf_configuration();
        if (actual.rx_lo_hz != rx_lo || actual.tx_lo_hz != tx_lo ||
            actual.rx_bandwidth_hz != requested.rx_bandwidth_hz ||
            actual.tx_bandwidth_hz != requested.tx_bandwidth_hz ||
            actual.sample_rate_hz != before.sample_rate_hz || actual.tx_enabled != before.tx_enabled)
            throw std::runtime_error("online U230 tuning readback mismatch");
        return actual;
    }
    api::U230RfConfiguration switch_r1_rate(const api::U230RfConfiguration& requested) {
        const auto hz = requested.sample_rate_hz;
        auto plan = u230::r1_clock_plan(hz);
        const bool loop = r1_loop;
        try {
            mute_tx();
            // Only a previous HB2 bypass changed registers behind no-OS.
            // Native clocks can have other dividers: preserve their state
            // until no-OS changes the complete chain.
            ad9361_ensm_force_state(phy,ENSM_STATE_ALERT);
            if ((spi(REG_STATE)&ENSM_STATE(~0))!=ENSM_STATE_ALERT)
                throw std::runtime_error("R1 failed to enter ALERT for rate change");
            if (report.sample_rate_hz > u230::native_max_hz) {
                check(ad9361_spi_write(phy->spi,REG_TX_ENABLE_FILTER_CTRL,0x58),"restore TX HB2");
                check(ad9361_spi_write(phy->spi,REG_RX_ENABLE_FILTER_CTRL,0x5c),"restore RX HB2");
            }
            check(ad9361_spi_write(phy->spi,REG_RX_CLOCK_DATA_DELAY,native_rx_delay),"native RX taps");
            check(ad9361_spi_write(phy->spi,REG_TX_CLOCK_DATA_DELAY,native_tx_delay),"native TX taps");
            ad9361_ensm_restore_prev_state(phy);

            check(ad9361_set_trx_path_clks(phy,plan.rx.data(),plan.tx.data()),"R1 base clocks and bandwidth");
            std::array<uint32_t,6> rx{},tx{};
            check(ad9361_get_trx_clock_chain(phy,rx.data(),tx.data()),"read R1 clocks");
            for (unsigned k=0;k<6;++k) {
                // 40 MHz reference, BBPLL modulus 2088960: half an LSB
                // is <10 Hz at the PLL and <2 Hz at the sample clock.
                const unsigned limit = k==0 ? 10 : k==1 ? 6 : k==2 ? 4 : 2;
                if (!near_hz(rx[k],plan.rx[k],limit) || !near_hz(tx[k],plan.tx[k],limit))
                    throw std::runtime_error("R1 clock chain mismatch at index "+std::to_string(k)+
                        " RX="+std::to_string(rx[k])+" TX="+std::to_string(tx[k]));
            }
            if (plan.bypass) {
                probe_double_rate(fast_rx_delay,fast_tx_delay,hz,100);
            } else {
                report.sample_rate_hz=report.tx_sample_rate_hz=hz;
                report.rx_delay=native_rx_delay;
                report.tx_delay=native_tx_delay;
                if (spi(REG_RX_CLOCK_DATA_DELAY)!=native_rx_delay ||
                    spi(REG_TX_CLOCK_DATA_DELAY)!=native_tx_delay)
                    throw std::runtime_error("R1 native delay mismatch");
                verify_link_clock(hz);
                observe(false,100);
                observe(true,100);
            }
            report.observation_ms=100;
            check_ready(true);
            set_rx_gain(0,requested.rx_gain_db[0]);
            const auto muted = read_rf_configuration();
            if (muted.sample_rate_hz!=hz || muted.rx_lo_hz!=requested.rx_lo_hz ||
                muted.tx_lo_hz!=requested.tx_lo_hz || muted.rx_bandwidth_hz!=requested.rx_bandwidth_hz ||
                muted.tx_bandwidth_hz!=requested.tx_bandwidth_hz || muted.rx_gain_db!=requested.rx_gain_db ||
                muted.rx_port!=requested.rx_port || muted.tx_port!=requested.tx_port || muted.tx_enabled)
                throw std::runtime_error("R1 retune changed RF settings");
            if (!requested.tx_enabled) return muted;
            enable_r1_tx(loop ? api::U230R1Route::DigitalLoopback : api::U230R1Route::Radio);
            if (!loop) set_tx_attenuation(0,requested.tx_attenuation_mdB[0]);
            return read_rf_configuration();
        } catch (const std::exception& e) {
            context.clear_error();
            try { mute_tx(); } catch(const std::exception& err) { std::cerr<<"R1_MUTE_FAILED "<<err.what()<<'\n'; }
            ready=false;
            throw std::runtime_error(std::string("R1 rate switch failed: ")+e.what());
        }
    }
    api::U230RfConfiguration configure_rf(const api::U230RfConfiguration& value) {
        if (r1_rx()) {
            try { return tune_rf(value, true); }
            catch (const std::invalid_argument&) { throw; }
            catch (const api::U230StateError&) { throw; }
            catch (...) { ready=false; throw; }
        }
        api::U230Ad9361Options validation;
        const auto requested_rate = value.sample_rate_hz == min_sample_rate - 1 ?
            min_sample_rate : value.sample_rate_hz;
        validation.sample_rate_hz=requested_rate;
        validation.rx_lo_hz=value.rx_lo_hz;validation.tx_lo_hz=value.tx_lo_hz;
        validation.bandwidth_hz=value.rx_bandwidth_hz;validate(validation);
        validation.bandwidth_hz=value.tx_bandwidth_hz;validate(validation);
        if((value.rx_lo_hz&1) || (value.tx_lo_hz&1))
            throw std::invalid_argument("U230 no-OS LO uses integer 2 Hz steps");
        if(value.rx_port>2 || value.tx_port>1)
            throw std::invalid_argument("invalid U230 RF port");
        for(unsigned c=0;c<2;++c) {
            if(value.rx_gain_db[c]<-3 || value.rx_gain_db[c]>77)
                throw std::invalid_argument("U230 RX gain outside -3..77 dB (LO-specific limits also apply)");
            if(value.tx_attenuation_mdB[c]>89750 || value.tx_attenuation_mdB[c]%250)
                throw std::invalid_argument("U230 attenuation requires 0..89750 mdB in 250 mdB steps");
        }
        if(!ready || !phy) throw std::runtime_error("initialize AD9361 before RF control");
        scoped_ad9361_context scope(&context);
        context.clear_error();
        try {
            const auto before=read_rf_configuration();
            const auto before_gain_table=ad9361_gt(phy);
            mute_tx();
            if(!sample_rate_matches(requested_rate,before.sample_rate_hz)) {
                if (!phy->bypass_rx_fir || !phy->bypass_tx_fir)
                    throw std::runtime_error("U230 sample-rate changes require RX/TX FIR bypass");
                check(ad9361_set_rx_sampling_freq(phy,requested_rate),"set shared sample rate");
                // The initialization sweep selects a common tap pair for 2R2T LVDS DDR.
                // Clock changes in FIR bypass reuse those taps.
                if (spi(REG_RX_CLOCK_DATA_DELAY) != report.rx_delay ||
                    spi(REG_TX_CLOCK_DATA_DELAY) != report.tx_delay)
                    throw std::runtime_error("sample-rate change altered calibrated LVDS delays");
            }
            const auto expected_rx_lo = before.rx_lo_hz == value.rx_lo_hz ? before.rx_lo_hz :
                expected_lo_readback(value.rx_lo_hz, phy->clks[RX_REFCLK]);
            const auto expected_tx_lo = before.tx_lo_hz == value.tx_lo_hz ? before.tx_lo_hz :
                expected_lo_readback(value.tx_lo_hz, phy->clks[TX_REFCLK]);
            const auto check_tuning = [&](const api::U230RfConfiguration& applied) {
                if (sample_rate_matches(requested_rate,applied.sample_rate_hz) && applied.rx_lo_hz == expected_rx_lo &&
                    applied.tx_lo_hz == expected_tx_lo && applied.rx_bandwidth_hz == value.rx_bandwidth_hz &&
                    applied.tx_bandwidth_hz == value.tx_bandwidth_hz) return;
                std::ostringstream error;
                error << "U230 RF readback mismatch (actual/expected) rate="
                      << applied.sample_rate_hz << '/' << requested_rate
                      << " RX LO=" << applied.rx_lo_hz << '/' << expected_rx_lo
                      << " TX LO=" << applied.tx_lo_hz << '/' << expected_tx_lo
                      << " RX bandwidth=" << applied.rx_bandwidth_hz << '/' << value.rx_bandwidth_hz
                      << " TX bandwidth=" << applied.tx_bandwidth_hz << '/' << value.tx_bandwidth_hz;
                throw std::runtime_error(error.str());
            };
            if(before.rx_lo_hz!=expected_rx_lo)
                check(ad9361_set_rx_lo_freq(phy,value.rx_lo_hz),"set shared RX LO");
            if(before.tx_lo_hz!=expected_tx_lo)
                check(ad9361_set_tx_lo_freq(phy,value.tx_lo_hz),"set shared TX LO");
            // Rate/LO changes may recalibrate filters; always apply both.
            check(ad9361_set_rx_rf_bandwidth(phy,value.rx_bandwidth_hz),"set RX bandwidth");
            check(ad9361_set_tx_rf_bandwidth(phy,value.tx_bandwidth_hz),"set TX bandwidth");
            check_ready();
            api::U230RfStreamOptions path;
            path.rx_port=value.rx_port;path.tx_port=value.tx_port;
            path.rx_gain_db=value.rx_gain_db;path.tx_attenuation_mdB=value.tx_attenuation_mdB;
            path.tx_enable=value.tx_enabled;
            const auto new_gain_table=ad9361_gt(phy);
            if(new_gain_table!=before_gain_table) {
                const auto& table=phy->gt_info[new_gain_table];
                const int32_t minimum=table.abs_gain_tbl[0];
                const int32_t maximum=table.abs_gain_tbl[table.max_index-1];
                // A tune carries forward each channel's gain. The new table
                // may not contain that value; verify the supported endpoint.
                for(unsigned c=0;c<2;++c) {
                    if(value.rx_gain_db[c]==before.rx_gain_db[c])
                        path.rx_gain_db[c]=std::clamp(value.rx_gain_db[c],minimum,maximum);
                }
            }
            // Validate tuning before enabling DMA/lowering attenuation.
            check_tuning(read_rf_configuration());
            configure_rf_stream(path);
            // Configuring attenuation must not implicitly enable RF: keeping
            // all four DAC lanes at zero is independent of the attenuation.
            if(!value.tx_enabled)
                for(unsigned c=0;c<2;++c)
                    check(ad9361_set_tx_attenuation(phy,c,value.tx_attenuation_mdB[c]),"program muted TX attenuation");
            const auto actual=read_rf_configuration();
            if(actual.rx_gain_db!=path.rx_gain_db || actual.tx_attenuation_mdB!=value.tx_attenuation_mdB ||
               actual.tx_enabled!=value.tx_enabled || actual.rx_port!=value.rx_port || actual.tx_port!=value.tx_port)
                throw std::runtime_error("U230 RF gain/attenuation/port/path readback mismatch");
            check_tuning(actual);
            return actual;
        } catch(...) {
            const auto error=std::current_exception();
            context.clear_error();
            try {mute_tx();} catch(const std::exception& e) {std::cerr<<"RF_MUTE_FAILED "<<e.what()<<'\n';}
            ready=false;std::rethrow_exception(error);
        }
    }
    api::U230Ad9361Report initialize(const api::U230Ad9361Options& o,bool single=false,bool double_rate=false) {
        validate(o); // Validation has no register side effects.
        scoped_ad9361_context scope(&context);
        const auto reference=report;
        context.clear_error();cleanup();report={};
        try {
            stage="board preflight";board_preflight();
            stage="no-OS initialization";
            auto param=u230_ad9361_default_init_param_template;
            param.two_rx_two_tx_mode_enable=single?0:1;
            param.lvds_mode_enable=1;
            adc_init.num_channels=single?2:4;
            dac_init.num_channels=adc_init.num_channels;
            if(single) {
                param.one_rx_one_tx_mode_use_rx_num=1;
                param.one_rx_one_tx_mode_use_tx_num=1;
                param.two_t_two_r_timing_enable=0;
            }
            param.single_data_rate_enable=0;param.single_port_mode_enable=0;param.half_duplex_mode_enable=0;
            param.reference_clk_rate=o.reference_clk_hz;param.aux_adc_rate=o.reference_clk_hz;
            param.rx_synthesizer_frequency_hz=o.rx_lo_hz;param.tx_synthesizer_frequency_hz=o.tx_lo_hz;
            param.rf_rx_bandwidth_hz=o.bandwidth_hz;param.rf_tx_bandwidth_hz=o.bandwidth_hz;
            param.tx_attenuation_mdB=89750; // Initialization-only image: no RF test waveform.
            param.digital_interface_tune_skip_mode=2;
            param.gpio_resetb.number=0;param.gpio_resetb.platform_ops=&ad9361_gpio_ops;
            for(auto p:{&param.gpio_sync,&param.gpio_cal_sw1,&param.gpio_cal_sw2}) {p->number=-1;p->platform_ops=&ad9361_gpio_ops;}
            param.rx_adc_init=&adc_init;param.tx_dac_init=&dac_init;
            check(ad9361_init(&phy,&param),"ad9361_init");
            stage="FIR/DAC/sample clock";
            check(ad9361_set_tx_fir_config(phy,u230_ad9361_tx_fir_config_template),"TX FIR config");
            check(ad9361_set_rx_fir_config(phy,u230_ad9361_rx_fir_config_template),"RX FIR config");
            for(auto& c:channels) c.sel=AXI_DAC_DATA_SEL_ZERO;
            check(axi_dac_init(&phy->tx_dac,&dac_init),"AXI DAC init");
            check(axi_dac_set_datasel(phy->tx_dac,-1,AXI_DAC_DATA_SEL_ZERO),"DAC zero source");
            // Generic DAC initialization writes RATE=3 after ADI post_setup.
            if(single) {
                write(tx_base+0x4c,1);
                write(tx_base+0x44,1);
            }
            check(ad9361_set_rx_sampling_freq(phy,o.sample_rate_hz),"sampling frequency");
            check(ad9361_set_rx_rf_bandwidth(phy,o.bandwidth_hz),"RX bandwidth");
            check(ad9361_set_tx_rf_bandwidth(phy,o.bandwidth_hz),"TX bandwidth");
            stage="RX/TX digital tune";
            std::array<uint32_t,6> rx{},tx{};
            check(ad9361_get_trx_clock_chain(phy,rx.data(),tx.data()),"save clock chain");
            phy->pdata->dig_interface_tune_skipmode=0;
            // Nonzero max keeps ADI's -EIO result (current-rate-only mode masks it).
            const auto tune_ret=ad9361_dig_tune(phy,61440000,static_cast<dig_tune_flags>(BE_VERBOSE|BE_MOREVERBOSE));
            check(ad9361_set_trx_clock_chain(phy,rx.data(),tx.data()),"restore clock chain");
            check(tune_ret,"RX/TX digital tune");
            check(ad9361_set_tx_attenuation(phy,TX1,89750),"TX1 attenuation");
            if(!single) check(ad9361_set_tx_attenuation(phy,TX2,89750),"TX2 attenuation");
            check_ready(single);report.rx_delay=spi(REG_RX_CLOCK_DATA_DELAY);report.tx_delay=spi(REG_TX_CLOCK_DATA_DELAY);
            check(ad9361_get_rx_sampling_freq(phy,&report.sample_rate_hz),"read RX rate");
            check(ad9361_get_tx_sampling_freq(phy,&report.tx_sample_rate_hz),"read TX rate");
            if(!sample_rate_matches(o.sample_rate_hz,report.sample_rate_hz) ||
               report.tx_sample_rate_hz!=report.sample_rate_hz)
                throw std::runtime_error("actual RX/TX rate differs from requested rate");
            stage="RX PN observation";observe(false,o.pn_observation_ms);
            stage="TX loopback PN observation";observe(true,o.pn_observation_ms);
            stage="final readiness";check_ready(single);
            report.observation_ms=o.pn_observation_ms;
            if(single) verify_link_clock(report.sample_rate_hz);
            if(single) {
                native_rx_delay=report.rx_delay; native_tx_delay=report.tx_delay;
                fast_rx_delay=reference.rx_delay; fast_tx_delay=reference.tx_delay;
            }
            if(double_rate) probe_double_rate(fast_rx_delay,fast_tx_delay);
            ready=!single;
            stage="complete";
            return report;
        } catch(const std::exception& e) {
            const std::string message=std::string("U230 AD9361 [")+stage+"]: "+e.what();
            cleanup();throw std::runtime_error(message);
        }
    }
};
u230_ad9361_controller::u230_ad9361_controller(u230_register_io io):impl(std::make_unique<Impl>(std::move(io))) {}
u230_ad9361_controller::~u230_ad9361_controller()=default;
api::U230Ad9361Report u230_ad9361_controller::initialize(const api::U230Ad9361Options& o){return impl->initialize(o);}
api::U230Ad9361Report u230_ad9361_controller::probe_1r1t(const api::U230Ad9361Options& o, bool double_rate) {
    if (o.sample_rate_hz!=61440000)
        throw std::invalid_argument("1R1T PN diagnostic requires a 61.44 MS/s base clock");
    if(!impl->ready || impl->report.sample_rate_hz!=61440000)
        throw std::invalid_argument("probe needs 2R2T reference at 61.44 MS/s");
    scoped_ad9361_context scope(&impl->context);
    impl->link_reference=impl->measure_link("reference");
    constexpr uint32_t nominal=uint64_t(245760000)*65536/125000000;
    if(impl->link_reference<nominal-nominal/200 || impl->link_reference>nominal+nominal/200)
        throw std::runtime_error("invalid 2R2T reference clock");
    return impl->initialize(o,true,double_rate);
}
void u230_ad9361_controller::prepare_r1_rx_probe() {
    if (!impl->phy || impl->ready || impl->adc_init.num_channels != 2 ||
        !u230::valid_r1_rate(impl->report.sample_rate_hz))
        throw std::invalid_argument("R1 RX needs a completed PN probe");
    scoped_ad9361_context scope(&impl->context);
    impl->check(ad9361_bist_prbs(impl->phy,BIST_DISABLE),"disable R1 PRBS");
    impl->check(ad9361_bist_loopback(impl->phy,0),"disable R1 loopback");
    configure_u230_rf_data_path(impl->registers,false);
    impl->check_ready(true);
    impl->verify_link_clock(impl->report.sample_rate_hz);
}
api::U230Ad9361Report u230_ad9361_controller::start_r1_rx(const api::U230Ad9361Options& base, uint32_t hz) {
    (void)u230::r1_clock_plan(hz);
    const auto result=probe_1r1t(base,hz==u230::r1_max_hz);
    prepare_r1_rx_probe();
    scoped_ad9361_context scope(&impl->context);
    impl->check(ad9361_set_rx_gain_control_mode(impl->phy,0,RF_GAIN_MGC),"R1 manual gain mode");
    impl->check(ad9361_set_rx_rf_gain(impl->phy,0,20),"R1 initial gain");
    impl->ready=true;
    if (hz!=result.sample_rate_hz) {
        auto config=impl->read_rf_configuration();
        config.sample_rate_hz=hz;
        impl->switch_r1_rate(config);
    }
    return impl->report;
}
bool u230_ad9361_controller::is_r1() const { return impl->ready && impl->r1_rx(); }
api::U230RfStreamReport u230_ad9361_controller::configure_rf_stream(const api::U230RfStreamOptions& o){return impl->configure_rf_stream(o);}
api::U230RfConfiguration u230_ad9361_controller::read_rf_configuration(){
    if(!impl->ready) throw std::runtime_error("initialize AD9361 before RF control");
    try {return impl->read_rf_configuration();}
    catch(...) {
        const auto error=std::current_exception();impl->context.clear_error();
        // read_rf_configuration's scope has unwound on error. Restore the
        // same phy's transport dispatcher before calling the ADI mute API.
        scoped_ad9361_context scope(&impl->context);
        try {impl->mute_tx();} catch(const std::exception& e) {std::cerr<<"RF_MUTE_FAILED "<<e.what()<<'\n';}
        impl->ready=false;std::rethrow_exception(error);
    }
}
api::U230RfConfiguration u230_ad9361_controller::configure_rf(const api::U230RfConfiguration& value){return impl->configure_rf(value);}
api::U230RfConfiguration u230_ad9361_controller::tune_rf(const api::U230RfConfiguration& value)
{
    return impl->tune_rf(value);
}
uint16_t u230_ad9361_controller::rx_gain_register(size_t channel) {
    if (channel > 1) throw std::invalid_argument("U230 RX gain requires channel 0 or 1");
    return channel == 0 ? REG_RX1_MANUAL_LMT_FULL_GAIN : REG_RX2_MANUAL_LMT_FULL_GAIN;
}
int32_t u230_ad9361_controller::set_rx_gain(size_t channel, int32_t gain_db) {
    return impl->set_rx_gain(channel, gain_db);
}
std::array<uint16_t, 3> u230_ad9361_controller::tx_attenuation_registers(size_t channel) {
    if (channel > 1) throw std::invalid_argument("U230 TX attenuation requires channel 0 or 1");
    if (channel == 0) return {REG_TX1_ATTEN_0, REG_TX1_ATTEN_1, REG_TX2_DIG_ATTEN};
    return {REG_TX2_ATTEN_0, REG_TX2_ATTEN_1, REG_TX2_DIG_ATTEN};
}
uint32_t u230_ad9361_controller::set_tx_attenuation(size_t channel, uint32_t attenuation_mdB) {
    return impl->set_tx_attenuation(channel, attenuation_mdB);
}
void u230_ad9361_controller::enable_r1_tx(api::U230R1Route route){impl->enable_r1_tx(route);}
void u230_ad9361_controller::mute_rf_tx(){impl->mute_rf_tx();}
bool u230_ad9361_controller::initialized() const {return impl->ready;}
}}
