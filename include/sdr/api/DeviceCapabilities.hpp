#ifndef SDR_API_DEVICE_CAPABILITIES_HPP
#define SDR_API_DEVICE_CAPABILITIES_HPP
#include "Device.hpp"
#include "U230Ad9361.hpp"
#include "U230Time.hpp"
#include "U230Reference.hpp"
#include "U230StreamCapabilities.hpp"
#include <chrono>
#include <functional>
#include <string>
namespace sdr { namespace api {
struct U230TimeContext {
    U230TimeSnapshot snapshot;
    uint64_t configuration_generation = 0;
    uint32_t sample_rate_hz = 0;
    bool rate_valid = false; // Init/rate change/failure requires explicit re-time.
};
struct U230TimePlan {
    U230TimeToken application;
    uint64_t configuration_generation = 0;
    uint64_t request_id = 0; // Host-session ticket; do not serialize/reuse on reopen.
};
// Optional side interface. Does not add slots to Device/streamer vtables.
// Borrowed pointer: keep the owning Device alive. Exceptions propagate; no
// unsupported operation is silently emulated with a cache or host time.
class API_EXPORT U230DeviceCapabilities {
public:
    virtual ~U230DeviceCapabilities() = default;
    virtual U230Ad9361Report initializeRf(const U230Ad9361Options& options = {}) = 0;
    virtual U230RfConfiguration getRfConfiguration() = 0;
    virtual U230RfConfiguration configureRf(const U230RfConfiguration&) = 0;
    virtual U230TimeContext getTimeContext() = 0;
    virtual uint64_t getTimeLastPps() = 0; // Throws before a valid selected PPS.
    virtual void setTimeNow(uint64_t tick) = 0;
    virtual U230TimePlan armTimeNextPps(uint64_t tick) = 0;
    // A wait timeout/cancel only stops waiting, NOT the armed hardware load.
    virtual U230TimeSnapshot waitTimeApplied(const U230TimePlan&,
        std::chrono::milliseconds timeout, const std::function<bool()>& cancelled = {}) = 0;
    virtual void cancelTimeNextPps() = 0;
    virtual std::vector<U230ClockSource> getClockSources() = 0;
    virtual std::vector<U230PpsSource> getTimeSources() = 0;
    virtual U230ClockSource getClockSource() = 0;
    virtual U230PpsSource getTimeSource() = 0;
    // While idle, select the reference and reload the current device tick
    // into the new epoch. Keeps the PPS source and returns the reference
    // generation. Use getReferenceStatus() to check lock separately.
    virtual uint32_t setClockSource(U230ClockSource) = 0;
    virtual void setTimeSource(U230PpsSource) = 0;
    virtual uint32_t setSyncSource(const U230ReferenceConfig&, U230PpsSource) = 0;
    virtual U230ReferenceStatus getReferenceStatus() = 0;
    virtual U230ReferenceStatus waitReferenceLocked(std::chrono::milliseconds,
        const std::function<bool()>& cancelled = {}) = 0;
    // Append new optional slots; do not reorder the existing RF/time methods.
    // Read-only CSR query through the same lease. Missing banks are absent;
    // transport/protocol failures propagate. Does not initialize RF or DMA.
    virtual U230StreamCapabilities getStreamCapabilities() = 0;
    // Hz, including endpoints. Safe to query before RF initialization.
    NumericRange getSampleRateRange() { return getStreamCapabilities().sampleRateRange(); }
};
// nullptr means explicitly unsupported (including older E-series/M300).
inline U230DeviceCapabilities* queryU230Capabilities(Device& device) noexcept {
    return dynamic_cast<U230DeviceCapabilities*>(&device);
}

// Separate optional capability so existing Device and U230DeviceCapabilities
// vtables are unchanged. Returns the applied signed hardware gain in dB.
class API_EXPORT U230RxGainControl {
public:
    virtual ~U230RxGainControl() = default;
    virtual int32_t setRxGain(size_t channel, int32_t gain_db) = 0;
};
inline U230RxGainControl* queryU230RxGainControl(Device& device) noexcept {
    return dynamic_cast<U230RxGainControl*>(&device);
}

class API_EXPORT U230TxAttenuationControl {
public:
    virtual ~U230TxAttenuationControl() = default;
    // Applied hardware attenuation in milli-dB, with 250 milli-dB steps.
    virtual uint32_t setTxAttenuation(size_t channel, uint32_t attenuation_mdB) = 0;
};
inline U230TxAttenuationControl* queryU230TxAttenuationControl(Device& device) noexcept {
    return dynamic_cast<U230TxAttenuationControl*>(&device);
}
// Switching the number of physical lanes requires released stream handles.
// Recalibrates both directions, mutes TX and starts a new epoch at zero.
class API_EXPORT U230PhysicalModeControl {
public:
    virtual ~U230PhysicalModeControl() = default;
    virtual U230Ad9361Report initializePhysicalMode(U230PhysicalMode mode,
                                                    const U230Ad9361Options& options = {}) = 0;
};
inline U230PhysicalModeControl* queryU230PhysicalModeControl(Device& device) noexcept {
    return dynamic_cast<U230PhysicalModeControl*>(&device);
}
class API_EXPORT U230R1TxControl {
public:
    virtual ~U230R1TxControl() = default;
    virtual void enableR1Tx(U230R1Route route) = 0;
};
class API_EXPORT U230StreamRecovery {
public:
    virtual ~U230StreamRecovery() = default;
    virtual void prepareRxRestart() = 0;
    virtual void muteRfTx() = 0;
};
inline U230StreamRecovery* queryU230StreamRecovery(Device& device) noexcept {
    return dynamic_cast<U230StreamRecovery*>(&device);
}
class API_EXPORT U230GpsControl {
public:
    virtual ~U230GpsControl() = default;
    // Returns a fresh, checksum-validated RMC sentence or an empty string.
    // The sentence has its own validity flag. It does not identify a PPS edge.
    virtual std::string readGpsRmc() = 0;
};
inline U230GpsControl* queryU230GpsControl(Device& device) noexcept {
    return dynamic_cast<U230GpsControl*>(&device);
}
}} // namespace sdr::api
#endif
