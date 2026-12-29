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
    // Diagnostic only: never leaves a 1R1T controller ready for IQ DMA.
    api::U230Ad9361Report probe_1r1t(const api::U230Ad9361Options&, bool double_rate);
    void prepare_r1_rx_probe();
    api::U230Ad9361Report start_r1_rx(const api::U230Ad9361Options& base, uint32_t hz);
    bool is_r1() const;
    api::U230RfStreamReport configure_rf_stream(const api::U230RfStreamOptions&);
    api::U230RfConfiguration read_rf_configuration();
    api::U230RfConfiguration configure_rf(const api::U230RfConfiguration&);
    api::U230RfConfiguration tune_rf(const api::U230RfConfiguration&);
    static uint16_t rx_gain_register(size_t channel);
    int32_t set_rx_gain(size_t channel, int32_t gain_db);
    static std::array<uint16_t, 3> tx_attenuation_registers(size_t channel);
    uint32_t set_tx_attenuation(size_t channel, uint32_t attenuation_mdB);
    void mute_rf_tx();
    void enable_r1_tx(api::U230R1Route route);
    bool initialized() const;
private:
    class Impl;
    std::unique_ptr<Impl> impl;
};
}}
