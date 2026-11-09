#include "m300_noos_platform.hpp"
#include <cstdlib>
#include <iomanip>
#include <iostream>
extern "C" {
#include "no_os_error.h"
}
using namespace sdr::driver;
namespace {
uint32_t ad9361_spi_addr_from_cmd(const uint8_t* data)
{
    const uint16_t cmd = (static_cast<uint16_t>(data[0]) << 8) | data[1];
    return cmd & 0x03ffu;
}

bool ad9361_spi_is_write(const uint8_t* data)
{
    const uint16_t cmd = (static_cast<uint16_t>(data[0]) << 8) | data[1];
    return (cmd & 0x8000u) != 0u;
}

uint32_t ad9361_spi_count(const uint8_t* data)
{
    const uint16_t cmd = (static_cast<uint16_t>(data[0]) << 8) | data[1];
    return ((cmd >> 12) & 0x7u) + 1u;
}

}
m300_noos_context::m300_noos_context(const m300_xdma_ctrl::sptr& ctrl)
    : _ctrl(ctrl)
{
    if (_ctrl) {
        try {
            _gpio_out = _ctrl->read_gpio_out(1.0);
            _gpio_oe = _ctrl->read_gpio_oe(1.0);
        } catch (...) {
            _gpio_out = 0x00000001u;
            _gpio_oe = 0x000001ffu;
        }
    }
}

int32_t m300_noos_context::spi_transfer(uint8_t* data, uint16_t bytes_number)
{
    if (!_ctrl || !data || bytes_number < 3) {
        return -EINVAL;
    }

    const bool is_write = ad9361_spi_is_write(data);
    const uint32_t reg = ad9361_spi_addr_from_cmd(data);
    const uint32_t count = ad9361_spi_count(data);
    if (bytes_number < count + 2u) {
        return -EINVAL;
    }

    try {
        const bool use_burst_write = std::getenv("M300_AD9361_SPI_BURST") != nullptr;
        const bool trace_spi = std::getenv("M300_AD9361_SPI_TRACE") != nullptr;
        if (trace_spi && is_write && count > 1u) {
            std::cout << "ad9361_spi_multi_write mode="
                      << (use_burst_write ? "burst" : "split")
                      << " start=0x" << std::hex
                      << std::setw(3) << std::setfill('0') << reg;
            for (uint32_t i = 0; i < count; ++i) {
                const uint16_t addr = static_cast<uint16_t>((reg - i) & 0x03ffu);
                std::cout << " [0x" << std::setw(3) << addr << "]=0x"
                          << std::setw(2) << static_cast<unsigned>(data[2u + i]);
            }
            std::cout << std::dec << "\n";
        }

        if (is_write && count > 1u && use_burst_write) {
            (void)_ctrl->ad9361_spi_write_burst(static_cast<uint16_t>(reg & 0x03ffu),
                                                data + 2u,
                                                count,
                                                1.0);
        } else {
            for (uint32_t i = 0; i < count; ++i) {
                const uint16_t addr = static_cast<uint16_t>((reg - i) & 0x03ffu);
                if (is_write) {
                    (void)_ctrl->ad9361_spi_write(addr, data[2u + i], 1.0);
                } else {
                    data[2u + i] = _ctrl->ad9361_spi_read(addr, 1.0);
                }
            }
        }
    } catch (...) {
        return -EIO;
    }

    return 0;
}

int32_t m300_noos_context::axi_read(uint32_t base, uint32_t offset, uint32_t* data)
{
    if (!_ctrl || !data) {
        return -EINVAL;
    }

    try {
        *data = _ctrl->read_axi(base + offset, 1.0);
    } catch (...) {
        return -EIO;
    }

    return 0;
}

int32_t m300_noos_context::axi_write(uint32_t base, uint32_t offset, uint32_t data)
{
    if (!_ctrl) {
        return -EINVAL;
    }

    try {
        (void)_ctrl->write_axi(base + offset, data, 1.0);
    } catch (...) {
        return -EIO;
    }

    return 0;
}

int32_t m300_noos_context::gpio_set_direction(uint32_t number, bool output, bool value)
{
    if (!_ctrl || number > 31u) {
        return -EINVAL;
    }

    const uint32_t mask = 1u << number;
    if (output) {
        _gpio_oe |= mask;
        if (value) {
            _gpio_out |= mask;
        } else {
            _gpio_out &= ~mask;
        }
    } else {
        _gpio_oe &= ~mask;
    }

    try {
        (void)_ctrl->write_gpio_out(_gpio_out, 1.0);
        (void)_ctrl->write_gpio_oe(_gpio_oe, 1.0);
    } catch (...) {
        return -EIO;
    }

    return 0;
}

int32_t m300_noos_context::gpio_set_value(uint32_t number, bool value)
{
    if (!_ctrl || number > 31u) {
        return -EINVAL;
    }

    const uint32_t mask = 1u << number;
    if (value) {
        _gpio_out |= mask;
    } else {
        _gpio_out &= ~mask;
    }

    try {
        (void)_ctrl->write_gpio_out(_gpio_out, 1.0);
    } catch (...) {
        return -EIO;
    }

    return 0;
}

int32_t m300_noos_context::gpio_get_value(uint32_t number, bool* value)
{
    if (!_ctrl || !value || number > 31u) {
        return -EINVAL;
    }

    try {
        const uint32_t gpio_in = _ctrl->read_gpio_in(1.0);
        *value = ((gpio_in >> number) & 0x1u) != 0u;
    } catch (...) {
        return -EIO;
    }

    return 0;
}

void sdr::driver::m300_noos_set_active_context(m300_noos_context* context)
{ ad9361_noos_set_active_context(context); }
m300_noos_context* sdr::driver::m300_noos_get_active_context()
{ return dynamic_cast<m300_noos_context*>(ad9361_noos_get_active_context()); }
