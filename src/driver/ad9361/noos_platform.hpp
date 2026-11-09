#pragma once
#include <cstdint>
extern "C" {
#include "no_os_gpio.h"
}
namespace sdr { namespace driver {
// One dispatcher for the shared ADI C core. Each device supplies its transport.
class ad9361_noos_context {
public:
    virtual ~ad9361_noos_context() = default;
    virtual int32_t spi_transfer(uint8_t*, uint16_t) = 0;
    virtual int32_t axi_read(uint32_t, uint32_t, uint32_t*) = 0;
    virtual int32_t axi_write(uint32_t, uint32_t, uint32_t) = 0;
    virtual int32_t gpio_set_direction(uint32_t, bool, bool) = 0;
    virtual int32_t gpio_set_value(uint32_t, bool) = 0;
    virtual int32_t gpio_get_value(uint32_t, bool*) = 0;
};
ad9361_noos_context* ad9361_noos_get_active_context();
void ad9361_noos_set_active_context(ad9361_noos_context*);
class scoped_ad9361_context {
public:
    explicit scoped_ad9361_context(ad9361_noos_context* context)
        : previous(ad9361_noos_get_active_context()) { ad9361_noos_set_active_context(context); }
    ~scoped_ad9361_context() { ad9361_noos_set_active_context(previous); }
    scoped_ad9361_context(const scoped_ad9361_context&) = delete;
    scoped_ad9361_context& operator=(const scoped_ad9361_context&) = delete;
private:
    ad9361_noos_context* previous;
};
}}
extern "C" const struct no_os_gpio_platform_ops ad9361_gpio_ops;
