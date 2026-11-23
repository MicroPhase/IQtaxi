#pragma once
// Test-only no-OS API boundary, NOT an AD9361 analog/calibration simulation.
// Production factory/control/controller/path verification all remain real.
#include "sdr/api/U230Ad9361.hpp"
#include "src/driver/ad9361/noos_platform.hpp"
#ifndef __STDC_VERSION__
#define __STDC_VERSION__ 199901L
#endif
extern "C" {
#include "ad9361.h"
#include "ad9361_api.h"
#include "axi_adc_core.h"
#include "axi_dac_core.h"
}
#include <functional>
#include <string>
#include <type_traits>
#include <stdexcept>
namespace noos_boundary {
inline sdr::api::U230RfConfiguration rf;
inline unsigned initializations=0, digital_sweeps=0, writes=0, missing_context=0;
inline no_os_clk rfpll_ref{};
inline int32_t loop=0;
inline uint32_t ensm=ENSM_MODE_FDD;
inline std::array<axi_adc_pn_sel,4> pn{};
inline std::function<void(uint32_t,uint32_t)> axi_write;
inline std::function<void(uint16_t,uint8_t)> spi_write;
inline std::string fail_set, wrong_get;
inline void touch(const char* op){if(!sdr::driver::ad9361_noos_get_active_context()){++missing_context;throw std::runtime_error("no active no-OS context");}++writes;if(fail_set==op)throw std::runtime_error("injected no-OS setter failure");}
}
extern "C" {
int32_t ad9361_init(ad9361_rf_phy** out,AD9361_InitParam* p){
    ++noos_boundary::initializations;*out=new ad9361_rf_phy{};
    (*out)->pdata=new std::remove_pointer_t<decltype((*out)->pdata)>{};
    (*out)->pdata->rx2tx2=true;
    (*out)->bypass_rx_fir=(*out)->bypass_tx_fir=true;
    noos_boundary::rfpll_ref.rate=80000000;
    (*out)->clks[RX_REFCLK]=(*out)->clks[TX_REFCLK]=&noos_boundary::rfpll_ref;
    noos_boundary::rf={};noos_boundary::rf.rx_lo_hz=p->rx_synthesizer_frequency_hz;
    noos_boundary::rf.tx_lo_hz=p->tx_synthesizer_frequency_hz;
    return 0;
}
int32_t ad9361_remove(ad9361_rf_phy* p){delete p->pdata;delete p->tx_dac;delete p;return 0;}
int32_t ad9361_set_rx_fir_config(ad9361_rf_phy*,AD9361_RXFIRConfig){return 0;}
int32_t ad9361_set_tx_fir_config(ad9361_rf_phy*,AD9361_TXFIRConfig){return 0;}
int32_t axi_dac_init(axi_dac** d,const struct axi_dac_init* p){*d=new axi_dac{};(*d)->base=p->base;return 0;}
int32_t axi_dac_set_datasel(axi_dac*,int32_t,axi_dac_data_sel s){for(unsigned c=0;c<4;++c)noos_boundary::axi_write(0x44a04418+c*0x40,s);return 0;}
int32_t ad9361_get_trx_clock_chain(ad9361_rf_phy*,uint32_t* rx,uint32_t* tx){for(unsigned n=0;n<6;++n)rx[n]=tx[n]=noos_boundary::rf.sample_rate_hz;return 0;}
int32_t ad9361_set_trx_clock_chain(ad9361_rf_phy*,uint32_t* rx,uint32_t*){noos_boundary::rf.sample_rate_hz=rx[5];return 0;}
int32_t ad9361_dig_tune(ad9361_rf_phy*,uint32_t,dig_tune_flags){
    ++noos_boundary::digital_sweeps;
    noos_boundary::spi_write(REG_RX_CLOCK_DATA_DELAY, 0x45);
    noos_boundary::spi_write(REG_TX_CLOCK_DATA_DELAY, 0x67);
    return 0;
}
int32_t ad9361_bist_prbs(ad9361_rf_phy* p,ad9361_bist_mode m){p->bist_prbs_mode=m;return 0;}
int32_t ad9361_bist_loopback(ad9361_rf_phy* p,int32_t m){p->bist_loopback_mode=m;noos_boundary::loop=m;return 0;}
int32_t ad9361_spi_write(no_os_spi_desc*,uint32_t a,uint32_t v){noos_boundary::spi_write(a,v);return 0;}
int32_t axi_adc_set_pnsel(axi_adc*,uint32_t c,axi_adc_pn_sel s){noos_boundary::pn.at(c)=s;return 0;}
int32_t ad9361_set_rx_gain_control_mode(ad9361_rf_phy*,uint8_t,uint8_t){return 0;}
int32_t ad9361_set_en_state_machine_mode(ad9361_rf_phy*,uint32_t m){noos_boundary::ensm=m;return 0;}
int32_t ad9361_get_en_state_machine_mode(ad9361_rf_phy*,uint32_t* m){*m=noos_boundary::ensm;return 0;}
#define SCALAR(name,field,type) \
int32_t ad9361_set_##name(ad9361_rf_phy*,type v){++noos_boundary::writes;if(noos_boundary::fail_set==#name)return -5;noos_boundary::rf.field=v;return 0;} \
int32_t ad9361_get_##name(ad9361_rf_phy*,type* v){*v=noos_boundary::rf.field+(noos_boundary::wrong_get==#name?1:0);return 0;}
int32_t ad9361_set_rx_sampling_freq(ad9361_rf_phy*,uint32_t v){
    ++noos_boundary::writes;
    noos_boundary::rf.sample_rate_hz=v==2083334 ? 2083333 : v;
    return 0;
}
int32_t ad9361_get_rx_sampling_freq(ad9361_rf_phy*,uint32_t* v){
    *v=noos_boundary::rf.sample_rate_hz+(noos_boundary::wrong_get=="rx_sampling_freq"?1:0);
    return 0;
}
int32_t ad9361_get_tx_sampling_freq(ad9361_rf_phy*,uint32_t* v){*v=noos_boundary::rf.sample_rate_hz;return 0;}
SCALAR(rx_rf_bandwidth,rx_bandwidth_hz,uint32_t)
SCALAR(tx_rf_bandwidth,tx_bandwidth_hz,uint32_t)
int32_t ad9361_set_rx_lo_freq(ad9361_rf_phy*,uint64_t v){
    ++noos_boundary::writes;
    if(noos_boundary::fail_set=="rx_lo_freq")return -5;
    noos_boundary::rf.rx_lo_hz=v==101000000 ? 100999998 : v;
    return 0;
}
int32_t ad9361_get_rx_lo_freq(ad9361_rf_phy*,uint64_t* v){
    *v=noos_boundary::rf.rx_lo_hz+(noos_boundary::wrong_get=="rx_lo_freq"?1:0);
    return 0;
}
SCALAR(tx_lo_freq,tx_lo_hz,uint64_t)
SCALAR(rx_rf_port_input,rx_port,uint32_t)
SCALAR(tx_rf_port_output,tx_port,uint32_t)
#undef SCALAR
int32_t ad9361_set_rx_rf_gain(ad9361_rf_phy*,uint8_t c,int32_t v){noos_boundary::touch("rx_gain");noos_boundary::rf.rx_gain_db.at(c)=v;return 0;}
int32_t ad9361_get_rx_rf_gain(ad9361_rf_phy*,uint8_t c,int32_t* v){*v=noos_boundary::rf.rx_gain_db.at(c)+(noos_boundary::wrong_get=="rx_gain"?1:0);return 0;}
int32_t ad9361_set_tx_attenuation(ad9361_rf_phy*,uint8_t c,uint32_t v){noos_boundary::touch("tx_atten");noos_boundary::rf.tx_attenuation_mdB.at(c)=v;return 0;}
int32_t ad9361_get_tx_attenuation(ad9361_rf_phy*,uint8_t c,uint32_t* v){*v=noos_boundary::rf.tx_attenuation_mdB.at(c)+(noos_boundary::wrong_get=="tx_atten"?250:0);return 0;}
}
