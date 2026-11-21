#pragma once
#include "u230_noos_platform.hpp"
#include "sdr/api/U230Ad9361.hpp"
#include <memory>
namespace sdr { namespace driver {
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
    void mute_rf_tx();
    bool initialized() const;
private:
    class Impl;
    std::unique_ptr<Impl> impl;
};
}}
