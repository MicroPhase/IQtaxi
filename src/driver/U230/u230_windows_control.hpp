#ifndef IQTAXI_U230_WINDOWS_CONTROL_HPP
#define IQTAXI_U230_WINDOWS_CONTROL_HPP

#include "u230_control_protocol.hpp"

namespace sdr::driver::u230 {

struct WindowsIoctlTiming;

class windows_control {
public:
    explicit windows_control(unsigned index);
    ~windows_control();
    windows_control(const windows_control&) = delete;
    windows_control& operator=(const windows_control&) = delete;

    response transact(const request& value, uint32_t timeout_ms) const;
    std::array<uint8_t, 4096> receive_iq_packet(uint32_t timeout_ms) const;
    void send_iq_packet(const std::array<uint8_t, 4096>& packet, uint32_t timeout_ms) const;
    void open_ring(bool transmit) const;
    void close_ring(bool transmit) const;
    void submit_ring(bool transmit, unsigned slot, uint32_t bytes, const uint8_t* data = nullptr,
                     WindowsIoctlTiming* timing = nullptr) const;
    bool reap_ring(bool transmit, unsigned slot, uint32_t bytes, uint8_t* data = nullptr) const;

private:
    friend class PcieTransport;
    bool ioctl(unsigned long code, void* input, unsigned long input_bytes,
               void* output, unsigned long output_bytes, unsigned long& returned,
               WindowsIoctlTiming* timing = nullptr) const;
    void* _handle;
};

} // namespace sdr::driver::u230

#endif
