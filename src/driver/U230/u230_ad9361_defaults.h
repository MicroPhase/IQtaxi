// U230 board defaults copied from the same-hardware M300 reference.
// Instance init structures are copied before use; no M300 transport dependency.
#ifndef U230_AD9361_DEFAULTS_H
#define U230_AD9361_DEFAULTS_H

#include "ad9361_api.h"
#include "axi_adc_core.h"
#include "axi_dac_core.h"

extern struct axi_adc_init u230_default_rx_adc_init;
extern struct axi_dac_init u230_default_tx_dac_init;
extern AD9361_InitParam u230_ad9361_default_init_param_template;
extern AD9361_RXFIRConfig u230_ad9361_rx_fir_config_template;
extern AD9361_TXFIRConfig u230_ad9361_tx_fir_config_template;

#endif // U230_AD9361_DEFAULTS_H
