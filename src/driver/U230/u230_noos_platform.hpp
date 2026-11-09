#pragma once
#include "../ad9361/noos_platform.hpp"
#include <functional>
#include <string>
namespace sdr { namespace driver {
struct u230_register_io {
    std::function<uint8_t(uint16_t)> read_spi;
    std::function<void(uint16_t,uint8_t)> write_spi;
    std::function<uint32_t(uint32_t)> read_axi;
    std::function<void(uint32_t,uint32_t)> write_axi;
};
// Owned by the controller; its caller holds the whole-device transaction lock.
class u230_noos_context final : public ad9361_noos_context {
public:
    explicit u230_noos_context(u230_register_io io) : io(std::move(io)) {}
    int32_t spi_transfer(uint8_t*,uint16_t) override;
    int32_t axi_read(uint32_t,uint32_t,uint32_t*) override;
    int32_t axi_write(uint32_t,uint32_t,uint32_t) override;
    int32_t gpio_set_direction(uint32_t,bool,bool) override;
    int32_t gpio_set_value(uint32_t,bool) override;
    int32_t gpio_get_value(uint32_t,bool*) override;
    const std::string& last_error() const { return error; }
    void clear_error() { error.clear(); }
private:
    u230_register_io io;
    std::string error;
    int32_t io_failure(const char* message);
};
}}
