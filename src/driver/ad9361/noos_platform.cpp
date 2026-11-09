#include "noos_platform.hpp"
#include <cstdlib>
#include <new>
extern "C" {
#include "no_os_error.h"
#include "no_os_spi.h"
}
using namespace sdr::driver;
namespace {
thread_local ad9361_noos_context* active_context = nullptr;
struct m300_gpio_desc { uint8_t direction = NO_OS_GPIO_IN; };
int32_t require_context(ad9361_noos_context** context) {
    *context = ad9361_noos_get_active_context();
    return *context ? 0 : -ENODEV;
}
}
void sdr::driver::ad9361_noos_set_active_context(ad9361_noos_context* context) { active_context=context; }
ad9361_noos_context* sdr::driver::ad9361_noos_get_active_context() { return active_context; }
extern "C" int32_t no_os_spi_init(struct no_os_spi_desc** desc,
                                  const struct no_os_spi_init_param* param)
{
    if (!desc || !param) {
        return -EINVAL;
    }

    no_os_spi_desc* descriptor =
        static_cast<no_os_spi_desc*>(std::calloc(1, sizeof(*descriptor)));
    if (!descriptor) {
        return -ENOMEM;
    }

    descriptor->device_id = param->device_id;
    descriptor->max_speed_hz = param->max_speed_hz;
    descriptor->chip_select = param->chip_select;
    descriptor->mode = param->mode;
    descriptor->bit_order = param->bit_order;
    descriptor->platform_ops = param->platform_ops;
    descriptor->fd_spi = -1;
    *desc = descriptor;
    return 0;
}

extern "C" int32_t no_os_spi_remove(struct no_os_spi_desc* desc)
{
    std::free(desc);
    return 0;
}

extern "C" int32_t no_os_spi_write_and_read(struct no_os_spi_desc* desc,
                                            uint8_t* data,
                                            uint16_t bytes_number)
{
    (void)desc;
    ad9361_noos_context* context = nullptr;
    const int32_t ret = require_context(&context);
    if (ret < 0) {
        return ret;
    }
    return context->spi_transfer(data, bytes_number);
}

extern "C" int32_t no_os_axi_io_read(uint32_t base, uint32_t offset, uint32_t* data)
{
    ad9361_noos_context* context = nullptr;
    const int32_t ret = require_context(&context);
    if (ret < 0) {
        return ret;
    }
    return context->axi_read(base, offset, data);
}

extern "C" int32_t no_os_axi_io_write(uint32_t base, uint32_t offset, uint32_t data)
{
    ad9361_noos_context* context = nullptr;
    const int32_t ret = require_context(&context);
    if (ret < 0) {
        return ret;
    }
    return context->axi_write(base, offset, data);
}

extern "C" int32_t m300_gpio_get(struct no_os_gpio_desc** desc,
                                 const struct no_os_gpio_init_param* param)
{
    if (!desc || !param || param->number < 0) {
        return -EINVAL;
    }

    no_os_gpio_desc* descriptor =
        static_cast<no_os_gpio_desc*>(std::calloc(1, sizeof(*descriptor)));
    if (!descriptor) {
        return -ENOMEM;
    }

    m300_gpio_desc* extra = new (std::nothrow) m300_gpio_desc();
    if (!extra) {
        std::free(descriptor);
        return -ENOMEM;
    }

    descriptor->port = param->port;
    descriptor->number = param->number;
    descriptor->pull = param->pull;
    descriptor->platform_ops = param->platform_ops;
    descriptor->extra = extra;
    *desc = descriptor;
    return 0;
}

extern "C" int32_t m300_gpio_get_optional(struct no_os_gpio_desc** desc,
                                          const struct no_os_gpio_init_param* param)
{
    if (!desc) {
        return -EINVAL;
    }
    if (!param || param->number < 0) {
        *desc = nullptr;
        return 0;
    }
    return m300_gpio_get(desc, param);
}

extern "C" int32_t m300_gpio_remove(struct no_os_gpio_desc* desc)
{
    if (!desc) {
        return 0;
    }
    delete static_cast<m300_gpio_desc*>(desc->extra);
    std::free(desc);
    return 0;
}

extern "C" int32_t m300_gpio_direction_input(struct no_os_gpio_desc* desc)
{
    if (!desc) {
        return -EINVAL;
    }

    ad9361_noos_context* context = nullptr;
    int32_t ret = require_context(&context);
    if (ret < 0) {
        return ret;
    }

    ret = context->gpio_set_direction(static_cast<uint32_t>(desc->number), false, false);
    if (ret == 0) {
        static_cast<m300_gpio_desc*>(desc->extra)->direction = NO_OS_GPIO_IN;
    }
    return ret;
}

extern "C" int32_t m300_gpio_direction_output(struct no_os_gpio_desc* desc,
                                              uint8_t value)
{
    if (!desc) {
        return -EINVAL;
    }

    ad9361_noos_context* context = nullptr;
    int32_t ret = require_context(&context);
    if (ret < 0) {
        return ret;
    }

    ret = context->gpio_set_direction(static_cast<uint32_t>(desc->number),
                                      true, value != 0);
    if (ret == 0) {
        static_cast<m300_gpio_desc*>(desc->extra)->direction = NO_OS_GPIO_OUT;
    }
    return ret;
}

extern "C" int32_t m300_gpio_get_direction(struct no_os_gpio_desc* desc,
                                           uint8_t* direction)
{
    if (!desc || !direction) {
        return -EINVAL;
    }
    *direction = static_cast<m300_gpio_desc*>(desc->extra)->direction;
    return 0;
}

extern "C" int32_t m300_gpio_set_value(struct no_os_gpio_desc* desc,
                                       uint8_t value)
{
    if (!desc) {
        return -EINVAL;
    }

    ad9361_noos_context* context = nullptr;
    const int32_t ret = require_context(&context);
    if (ret < 0) {
        return ret;
    }
    return context->gpio_set_value(static_cast<uint32_t>(desc->number), value != 0);
}

extern "C" int32_t m300_gpio_get_value(struct no_os_gpio_desc* desc,
                                       uint8_t* value)
{
    if (!desc || !value) {
        return -EINVAL;
    }

    ad9361_noos_context* context = nullptr;
    const int32_t ret = require_context(&context);
    if (ret < 0) {
        return ret;
    }

    bool high = false;
    const int32_t get_ret =
        context->gpio_get_value(static_cast<uint32_t>(desc->number), &high);
    if (get_ret < 0) {
        return get_ret;
    }
    *value = high ? NO_OS_GPIO_HIGH : NO_OS_GPIO_LOW;
    return 0;
}

extern "C" const struct no_os_gpio_platform_ops m300_gpio_ops = {
    m300_gpio_get,
    m300_gpio_get_optional,
    m300_gpio_remove,
    m300_gpio_direction_input,
    m300_gpio_direction_output,
    m300_gpio_get_direction,
    m300_gpio_set_value,
    m300_gpio_get_value
};

extern "C" const struct no_os_gpio_platform_ops ad9361_gpio_ops = {
    m300_gpio_get, m300_gpio_get_optional, m300_gpio_remove,
    m300_gpio_direction_input, m300_gpio_direction_output, m300_gpio_get_direction,
    m300_gpio_set_value, m300_gpio_get_value
};
