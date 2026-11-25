#pragma once
#include "u230_noos_platform.hpp"
#include "sdr/api/U230ControlDevice.hpp"
#include <array>
#include <memory>
namespace sdr { namespace driver {
// Raised before touching RF hardware when the public streamers must settle.
class u230_rf_reconfigure_required : public api::U230StateError {
public:
    using api::U230StateError::U230StateError;
};

class u230_ad9361_controller {
public:
    explicit u230_ad9361_controller(u230_register_io);
    ~u230_ad9361_controller();
    u230_ad9361_controller(const u230_ad9361_controller&) = delete;
    u230_ad9361_controller& operator=(const u230_ad9361_controller&) = delete;
    api::U230Ad9361Report initialize(const api::U230Ad9361Options&);
    api::U230RfStreamReport configure_rf_stream(const api::U230RfStreamOptions&);
    api::U230RfConfiguration read_rf_configuration();
    api::U230RfConfiguration configure_rf(const api::U230RfConfiguration&);
    api::U230RfConfiguration tune_rf(const api::U230RfConfiguration&);
    static uint16_t rx_gain_register(size_t channel);
    int32_t set_rx_gain(size_t channel, int32_t gain_db);
    static std::array<uint16_t, 3> tx_attenuation_registers(size_t channel);
    uint32_t set_tx_attenuation(size_t channel, uint32_t attenuation_mdB);
    void mute_rf_tx();
    bool initialized() const;
private:
    class Impl;
    std::unique_ptr<Impl> impl;
};
}}
