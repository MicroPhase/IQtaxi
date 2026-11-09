#include "u230_ad9361_controller.hpp"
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
void validate(const api::U230Ad9361Options& o) {
    if(o.sample_rate_hz<2083334 || o.sample_rate_hz>61440000)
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
    explicit Impl(u230_register_io io): context(std::move(io)) {}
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
            for(auto v:result) std::cout<<" 0x"<<std::hex<<v;std::cout<<std::dec<<'\n';
            for(auto v:result) if(v&(AXI_ADC_PN_ERR|AXI_ADC_PN_OOS)) throw std::runtime_error("PN_ERR/PN_OOS observed");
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
            if(report.sample_rate_hz!=o.sample_rate_hz || report.tx_sample_rate_hz!=o.sample_rate_hz)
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
bool u230_ad9361_controller::initialized() const {return impl->ready;}
}}
