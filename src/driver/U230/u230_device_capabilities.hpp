#ifndef IQTAXI_U230_DEVICE_CAPABILITIES_HPP
#define IQTAXI_U230_DEVICE_CAPABILITIES_HPP
#include "sdr/api/DeviceCapabilities.hpp"
#include "sdr/api/U230ControlDevice.hpp"
#include <mutex>
#include <optional>
namespace sdr { namespace driver {
class u230_device_capabilities : public api::U230DeviceCapabilities,
    public api::U230RxGainControl, public api::U230TxAttenuationControl, public api::U230StreamRecovery,
    public api::U230GpsControl, public api::U230R1TxControl {
public:
    explicit u230_device_capabilities(int fpga_id);
    api::U230StreamCapabilities getStreamCapabilities() override;
    api::U230Ad9361Report initializeRf(const api::U230Ad9361Options&) override;
    api::U230RfConfiguration getRfConfiguration() override;
    api::U230RfConfiguration configureRf(const api::U230RfConfiguration&) override;
    int32_t setRxGain(size_t channel, int32_t gain_db) override;
    uint32_t setTxAttenuation(size_t channel, uint32_t attenuation_mdB) override;
    void prepareRxRestart() override;
    void muteRfTx() override;
    void enableR1Tx(api::U230R1Route route) override;
    std::string readGpsRmc() override;
    api::U230TimeContext getTimeContext() override;
    uint64_t getTimeLastPps() override;
    void setTimeNow(uint64_t) override;
    api::U230TimePlan armTimeNextPps(uint64_t) override;
    api::U230TimeSnapshot waitTimeApplied(const api::U230TimePlan&, std::chrono::milliseconds,
        const std::function<bool()>&) override;
    void cancelTimeNextPps() override;
    std::vector<api::U230ClockSource> getClockSources() override;
    std::vector<api::U230PpsSource> getTimeSources() override;
    api::U230ClockSource getClockSource() override;
    api::U230PpsSource getTimeSource() override;
    uint32_t setClockSource(api::U230ClockSource) override;
    void setTimeSource(api::U230PpsSource) override;
    uint32_t setSyncSource(const api::U230ReferenceConfig&, api::U230PpsSource) override;
    api::U230ReferenceStatus getReferenceStatus() override;
    api::U230ReferenceStatus waitReferenceLocked(std::chrono::milliseconds,
        const std::function<bool()>&) override;
protected:
    std::shared_ptr<api::U230ControlDevice> _control;
    // Lock order is capability -> control transaction lock, never reversed.
    // Waits must release this lock so another thread can explicitly cancel.
    std::recursive_mutex _configuration_mutex;
    // Caller holds _configuration_mutex. A failed RF transaction advances
    // the generation too: never treat a faulted controller as a fresh open.
    api::U230Ad9361Report initialize_rf(const api::U230Ad9361Options&, std::optional<api::U230PhysicalMode>);
    bool rf_unconfigured() const { return _generation == 0; }
private:
    std::mutex _gps_mutex;
    uint64_t _generation = 0, _time_request_id = 0;
    uint32_t _rate = 0;
    std::optional<api::U230TimePlan> _pending_time;
};
}}
#endif
