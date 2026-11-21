#include <errno.h>
#include <stdio.h>
#include "ad9361.h"
#include "ad9361_util.h"
#include "no_os_spi.h"

static uint32_t test_clkrf;
static uint32_t test_rx_sample_rate;

/* Inject clock readback independently from the cached programmed rates. */
uint32_t clk_get_rate(struct ad9361_rf_phy *phy, struct refclk_scale *scale)
{
    if (scale->source == CLKRF_CLK)
        return test_clkrf;
    if (scale->source == RX_SAMPL_CLK)
        return test_rx_sample_rate;
    return phy->clks[scale->source]->rate;
}

static int test_gain_clock(void)
{
    struct ad9361_phy_platform_data pdata = {0};
    struct no_os_spi_desc spi = {0};
    struct ad9361_rf_phy phy = { .pdata = &pdata, .spi = &spi, .bbpll_initialized = true };
    struct no_os_clk clocks[NUM_AD9361_CLKS] = {0};
    struct refclk_scale scales[NUM_AD9361_CLKS] = {0};
    uint32_t rates[] = {983040000, 30720000, 30720000, 30720000, 30720000, 30720000};

    pdata.dig_interface_tune_fir_disable = true;
    pdata.gain_ctrl.dec_pow_measuremnt_duration = 16;
    for (unsigned i = BBPLL_CLK; i <= TX_SAMPL_CLK; ++i) {
        const unsigned rate_index = (i >= DAC_CLK) ? i - DAC_CLK + 1 : i - BBPLL_CLK;
        clocks[i].rate = rates[rate_index];
        scales[i].source = i;
        phy.clks[i] = &clocks[i];
        phy.ref_clk_scale[i] = &scales[i];
    }
    test_rx_sample_rate = 30720000;
    test_clkrf = 0;
    if (ad9361_set_trx_clock_chain(&phy, rates, rates) != -EINVAL)
        return 1;
    test_clkrf = 499;
    if (ad9361_set_trx_clock_chain(&phy, rates, rates) != -EINVAL)
        return 1;
    test_clkrf = 30720000;
    test_rx_sample_rate = 0;
    if (ad9361_set_trx_clock_chain(&phy, rates, rates) != -EINVAL)
        return 1;
    test_rx_sample_rate = 100000000;
    if (ad9361_set_trx_clock_chain(&phy, rates, rates) != -EINVAL)
        return 1;
    test_rx_sample_rate = 30720000;
    pdata.gain_ctrl.dec_pow_measuremnt_duration = 0;
    return ad9361_set_trx_clock_chain(&phy, rates, rates) != -EINVAL;
}

int main(void)
{
    struct refclk_scale scale = { .mult = 2, .div = 3, .source = ADC_CLK, .parent_source = BBPLL_CLK };
    uint32_t zero = 0;
    uint32_t valid_parent = 40000000;
    struct no_os_clk parent_clock = { .rate = 0 };
    struct no_os_clk adc_clock = { .rate = 10000000 };
    struct ad9361_rf_phy phy = {0};
    phy.clks[BBPLL_CLK] = &parent_clock;
    phy.clks[ADC_CLK] = &adc_clock;
    if (ad9361_clk_factor_round_rate(&scale, 61440000, &zero) != -EINVAL ||
        ad9361_clk_factor_round_rate(&scale, 0, &valid_parent) != -EINVAL ||
        ad9361_clk_factor_set_rate(&scale, 61440000, 0) != -EINVAL ||
        ad9361_clk_factor_set_rate(&scale, 0, valid_parent) != -EINVAL ||
        no_os_clk_set_rate(&phy, &scale, 61440000) != -EINVAL ||
        scale.mult != 2 || scale.div != 3 || adc_clock.rate != 10000000)
        return 1;
    if (test_gain_clock())
        return 1;
    puts("PASS AD9361 clock scaler and gain update reject invalid rates before SPI");
    return 0;
}
