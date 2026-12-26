#include "u230_ad9361_controller.hpp"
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
    void cleanup() noexcept { if(phy){ad9361_remove(phy);phy=nullptr;} ready=false; }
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
    void check_ready() {
        report.rx_pll=spi(0x247);report.tx_pll=spi(0x287);
        if(!(report.rx_pll&2) || !(report.tx_pll&2)) throw std::runtime_error("RFPLL not locked");
        const auto port=spi(REG_PARALLEL_PORT_CONF_3);
        if(!phy->pdata->rx2tx2 || !(port&LVDS_MODE) || (port&(SINGLE_DATA_RATE|SINGLE_PORT_MODE)) ||
           (read(rx_base+0x44)&AXI_ADC_R1_MODE) || (read(tx_base+0x48)&(1u<<5)))
            throw std::runtime_error("AD9361/AXI core mode is not 2R2T LVDS DDR");
        report.rx_core_status=read(rx_base+0x5c);report.tx_core_status=read(tx_base+0x5c);
        if((read(rx_base+0x40)&3)!=3 || (read(tx_base+0x40)&3)!=3 ||
           !(report.rx_core_status&1) || !(report.tx_core_status&1))
            throw std::runtime_error("AXI RX/TX reset/status not ready");
    }
    void observe(bool tx,uint32_t milliseconds) {
        const auto saved_loop=phy->bist_loopback_mode;
        const auto saved_prbs=phy->bist_prbs_mode;
        const auto saved_bist=phy->bist_config;
        std::array<uint32_t,4> ctrl{},pn{},dsel{},corr{};
        // Finish saving before changing the test configuration.
        for(unsigned c=0;c<4;++c) {
            ctrl[c]=read(rx_base+0x400+c*0x40);pn[c]=read(rx_base+0x418+c*0x40);
            dsel[c]=read(tx_base+0x418+c*0x40);corr[c]=read(tx_base+0x414+c*0x40);
        }
        auto restore=[&] {
            check(ad9361_bist_loopback(phy,saved_loop),"restore loopback");
            check(ad9361_bist_prbs(phy,saved_prbs),"restore PRBS");
            check(ad9361_spi_write(phy->spi,REG_BIST_CONFIG,saved_bist),"restore BIST config");
            phy->bist_config=saved_bist;
            for(unsigned c=0;c<4;++c) {
                write(rx_base+0x400+c*0x40,ctrl[c]);write(rx_base+0x418+c*0x40,pn[c]);
                write(tx_base+0x418+c*0x40,dsel[c]);write(tx_base+0x414+c*0x40,corr[c]);
            }
            write(tx_base+0x44,1);
        };
        // Error latch is checked before entry; restoration must also be attempted after errors.
        try {
            check(ad9361_bist_prbs(phy,tx?BIST_DISABLE:BIST_INJ_RX),"set PRBS");
            check(ad9361_bist_loopback(phy,tx?1:0),"set loopback");
            for(unsigned c=0;c<4;++c) {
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
            for(unsigned c=0;c<4;++c) {
                check(axi_adc_set_pnsel(phy->rx_adc,c,tx?AXI_ADC_PN9:AXI_ADC_PN_CUSTOM),"negative PN select");
                write(rx_base+0x404+c*0x40,AXI_ADC_PN_ERR|AXI_ADC_PN_OOS);
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                negative[c]=read(rx_base+0x404+c*0x40);
                if(!(negative[c]&(AXI_ADC_PN_ERR|AXI_ADC_PN_OOS)))
                    throw std::runtime_error("PN checker did not detect mismatched sequence on component "+std::to_string(c));
                check(axi_adc_set_pnsel(phy->rx_adc,c,tx?AXI_ADC_PN_CUSTOM:AXI_ADC_PN9),"restore correct PN select");
            }
            std::cout<<(tx?"TX":"RX")<<"_PN_NEGATIVE I0/Q0/I1/Q1=";
            for(auto v:negative) std::cout<<" 0x"<<std::hex<<v;
            std::cout<<std::dec<<'\n';
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            for(unsigned c=0;c<4;++c) write(rx_base+0x404+c*0x40,AXI_ADC_PN_ERR|AXI_ADC_PN_OOS);
            auto& result=tx?report.tx_pn_status:report.rx_pn_status; result.fill(0);
            uint32_t elapsed=0;
            while(elapsed<milliseconds) {
                const uint32_t interval=std::min(100u,milliseconds-elapsed);
                std::this_thread::sleep_for(std::chrono::milliseconds(interval));elapsed+=interval;
                if(!(read(rx_base+0x5c)&1)) throw std::runtime_error("RX link lost ready during PN observation");
                for(unsigned c=0;c<4;++c) result[c]|=read(rx_base+0x404+c*0x40);
            }
            std::cout<<(tx?"TX":"RX")<<"_PN ms="<<milliseconds<<" I0/Q0/I1/Q1=";
            for(auto v:result) std::cout<<" 0x"<<std::hex<<v;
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
                for(unsigned c=0;c<4;++c)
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
                            for(unsigned c=0;c<4;++c) write(rx_base+0x404+c*0x40,AXI_ADC_PN_ERR|AXI_ADC_PN_OOS);
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                            for(unsigned c=0;c<4;++c)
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
                    for(unsigned c=0;c<4;++c) std::cerr<<" lane"<<c<<"=0x"<<std::hex<<pass[clock][c]<<std::dec;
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
        check(ad9361_set_tx_attenuation(phy,TX2,89750),"mute TX2");
        check(axi_dac_set_datasel(phy->tx_dac,-1,AXI_DAC_DATA_SEL_ZERO),"mute DAC source");
        for(unsigned c=0;c<2;++c) {
            uint32_t attenuation=0;
            check(ad9361_get_tx_attenuation(phy,c,&attenuation),"mute attenuation readback");
            if(attenuation!=89750) throw std::runtime_error("mute attenuation readback mismatch");
        }
        for(unsigned c=0;c<4;++c)
            if(read(tx_base+0x418+c*0x40)!=AXI_DAC_DATA_SEL_ZERO)
                throw std::runtime_error("mute DAC source readback mismatch");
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
        if (!phy->pdata->rx2tx2 || phy->pdata->split_gt)
            throw std::runtime_error("U230 online RX gain requires the full 2R2T gain table");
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
        if (!ready || !phy) throw std::runtime_error("initialize AD9361 before TX attenuation control");
        if (!phy->pdata->rx2tx2 || phy->pdata->update_tx_gain_via_alert)
            throw std::runtime_error("U230 online TX attenuation requires immediate 2R2T updates");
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
            if(read(tx_base+0x418+c*0x40)!=source)
                throw std::runtime_error("RF DAC lane source mismatch");
        for(unsigned c=0;c<2;++c) {
            check(ad9361_get_rx_rf_gain(phy,c,&value.rx_gain_db[c]),"RX gain readback");
            check(ad9361_get_tx_attenuation(phy,c,&value.tx_attenuation_mdB[c]),"TX attenuation readback");
        }
        return value;
    }
    api::U230RfConfiguration tune_rf(const api::U230RfConfiguration& requested) {
        api::U230Ad9361Options validation;
        validation.sample_rate_hz = requested.sample_rate_hz == min_sample_rate - 1 ?
            min_sample_rate : requested.sample_rate_hz;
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
        const auto calibrated_tx_lo = phy->last_tx_quad_cal_freq;
        const auto tx_delta = tx_lo > calibrated_tx_lo ? tx_lo - calibrated_tx_lo : calibrated_tx_lo - tx_lo;
        if (!sample_rate_matches(validation.sample_rate_hz, before.sample_rate_hz) ||
            requested.rx_bandwidth_hz != before.rx_bandwidth_hz ||
            requested.tx_bandwidth_hz != before.tx_bandwidth_hz ||
            rx_gain_band(rx_lo) != rx_gain_band(before.rx_lo_hz) ||
            (tx_lo != before.tx_lo_hz && phy->auto_cal_en && tx_delta > phy->cal_threshold_freq))
            throw u230_rf_reconfigure_required("U230 clock or RF calibration requires settled streamers");

        if (rx_lo != before.rx_lo_hz)
            check(ad9361_set_rx_lo_freq(phy, requested.rx_lo_hz), "online RX LO");
        if (tx_lo != before.tx_lo_hz)
            check(ad9361_set_tx_lo_freq(phy, requested.tx_lo_hz), "online TX LO");
        check_ready();
        const auto actual = read_rf_configuration();
        if (actual.rx_lo_hz != rx_lo || actual.tx_lo_hz != tx_lo ||
            actual.rx_bandwidth_hz != requested.rx_bandwidth_hz ||
            actual.tx_bandwidth_hz != requested.tx_bandwidth_hz ||
            actual.sample_rate_hz != before.sample_rate_hz || actual.tx_enabled != before.tx_enabled)
            throw std::runtime_error("online U230 tuning readback mismatch");
        return actual;
    }
    api::U230RfConfiguration configure_rf(const api::U230RfConfiguration& value) {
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
    api::U230Ad9361Report initialize(const api::U230Ad9361Options& o) {
        validate(o); // Validation has no register side effects.
        scoped_ad9361_context scope(&context);
        context.clear_error();cleanup();report={};
        try {
            stage="board preflight";board_preflight();
            stage="no-OS initialization";
            auto param=u230_ad9361_default_init_param_template;
            param.two_rx_two_tx_mode_enable=1;param.lvds_mode_enable=1;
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
            check(ad9361_set_tx_attenuation(phy,TX2,89750),"TX2 attenuation");
            check_ready();report.rx_delay=spi(REG_RX_CLOCK_DATA_DELAY);report.tx_delay=spi(REG_TX_CLOCK_DATA_DELAY);
            check(ad9361_get_rx_sampling_freq(phy,&report.sample_rate_hz),"read RX rate");
            check(ad9361_get_tx_sampling_freq(phy,&report.tx_sample_rate_hz),"read TX rate");
            if(!sample_rate_matches(o.sample_rate_hz,report.sample_rate_hz) ||
               report.tx_sample_rate_hz!=report.sample_rate_hz)
                throw std::runtime_error("actual RX/TX rate differs from requested rate");
            stage="RX PN observation";observe(false,o.pn_observation_ms);
            stage="TX loopback PN observation";observe(true,o.pn_observation_ms);
            stage="final readiness";check_ready();
            report.observation_ms=o.pn_observation_ms;ready=true;stage="complete";return report;
        } catch(const std::exception& e) {
            const std::string message=std::string("U230 AD9361 [")+stage+"]: "+e.what();
            cleanup();throw std::runtime_error(message);
        }
    }
};
u230_ad9361_controller::u230_ad9361_controller(u230_register_io io):impl(std::make_unique<Impl>(std::move(io))) {}
u230_ad9361_controller::~u230_ad9361_controller()=default;
api::U230Ad9361Report u230_ad9361_controller::initialize(const api::U230Ad9361Options& o){return impl->initialize(o);}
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
void u230_ad9361_controller::mute_rf_tx(){impl->mute_rf_tx();}
bool u230_ad9361_controller::initialized() const {return impl->ready;}
}}
