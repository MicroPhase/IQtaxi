#ifndef SDR_API_U230_CONTROL_DEVICE_HPP
#define SDR_API_U230_CONTROL_DEVICE_HPP

#include <cstdint>
#include "U230Ad9361.hpp"
#include <memory>
#include <stdexcept>
#include <string>

namespace sdr { namespace api {

struct U230ControlInfo {
    uint32_t build_id = 0;
    uint32_t capabilities = 0;
};

class U230RemoteError : public std::runtime_error {
public:
    U230RemoteError(uint16_t status, const std::string& message)
        : std::runtime_error(message), _status(status) {}
    uint16_t status() const noexcept { return _status; }
private:
    uint16_t _status;
};

class U230ControlDevice {
public:
    explicit U230ControlDevice(int fpga_id = 0);
    ~U230ControlDevice();

    U230ControlDevice(U230ControlDevice&&) noexcept;
    U230ControlDevice& operator=(U230ControlDevice&&) noexcept;
    U230ControlDevice(const U230ControlDevice&) = delete;
    U230ControlDevice& operator=(const U230ControlDevice&) = delete;

    const U230ControlInfo& info() const;
    // Holds exclusive control for the complete no-OS init + four-component PN validation.
    U230Ad9361Report initializeAd9361(const U230Ad9361Options& options = {});
    uint32_t peek(uint32_t byte_address);
    void poke(uint32_t byte_address, uint32_t value);
    uint8_t readSpi8(uint16_t address);
    void writeSpi8(uint16_t address, uint8_t value);
    uint32_t readAxi32(uint32_t byte_address);
    void writeAxi32(uint32_t byte_address, uint32_t value);

private:
    class Impl;
    std::unique_ptr<Impl> _impl;
};

}} // namespace sdr::api

#endif
