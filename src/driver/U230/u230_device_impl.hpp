#ifndef IQTAXI_U230_DEVICE_IMPL_HPP
#define IQTAXI_U230_DEVICE_IMPL_HPP

#include "sdr/api/Device.hpp"
#include "u230_device_capabilities.hpp"

namespace sdr { namespace driver {

// One control session and optional capabilities; stream adapters are separate.
class u230_rx_streamer;
class u230_tx_streamer;

class u230_device_impl final : public api::Device, public u230_device_capabilities, public api::U230PhysicalModeControl {
public:
    explicit u230_device_impl(const std::string& address);
    ~u230_device_impl() override;

    int fpga_id() const noexcept;
    const std::string& address() const noexcept;
    const api::U230ControlInfo& control_info() const;
    std::string get_device_name() override;
    const api::DeviceProfile& get_profile() const override;
    api::rx_streamer::sptr get_rx_stream() override;
    api::tx_streamer::sptr get_tx_stream() override;
    uint64_t getTimeTicks() override;
    void setTimestamp(uint64_t timestamp, uint32_t mode) override;
    void set_channel_enable(uint32_t mask) override;
    uint32_t getSampleRate() override;
    void setSampleRate(double rate) override;
    api::U230Ad9361Report initializePhysicalMode(api::U230PhysicalMode,
                                               const api::U230Ad9361Options&) override;
    api::U230RfConfiguration configureRf(const api::U230RfConfiguration&) override;
    void set_rx_freq(uint64_t frequency, size_t channel) override;
    void set_tx_freq(uint64_t frequency, size_t channel) override;
    uint64_t get_rx_freq(size_t channel) override;
    uint64_t get_tx_freq(size_t channel) override;
    uint32_t get_rx_gain(size_t channel) override;
    uint32_t get_tx_atten(size_t channel) override;
    void set_rx_gain(uint32_t gain, size_t channel) override;
    void set_tx_atten(uint32_t attenuation, size_t channel) override;
    void set_dma_mode(uint32_t mode) override;

private:
    std::weak_ptr<u230_rx_streamer> _rx_stream;
    std::weak_ptr<u230_tx_streamer> _tx_stream;
    const std::shared_ptr<std::recursive_mutex> _stream_lifecycle = std::make_shared<std::recursive_mutex>();
    const int _fpga_id;
    const std::string _address;
};

}} // namespace sdr::driver
#endif
