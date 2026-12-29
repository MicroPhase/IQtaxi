#include "u230_device_capabilities.hpp"
#include "u230_gps_rmc.hpp"
#include <thread>
#include <stdexcept>
#include <atomic>
#include <limits>
namespace sdr { namespace driver {
api::U230StreamCapabilities u230_device_capabilities::getStreamCapabilities() {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    return _control->getStreamCapabilities();
}
namespace {
uint64_t allocate_time_request() {
    static std::atomic<uint64_t> sequence{0};
    auto previous=sequence.load(std::memory_order_relaxed);
    do {
        if(previous==std::numeric_limits<uint64_t>::max())
            throw std::overflow_error("U230 host time request identity exhausted");
    } while(!sequence.compare_exchange_weak(previous,previous+1,std::memory_order_relaxed));
    return previous+1;
}
}
u230_device_capabilities::u230_device_capabilities(int id)
    : _control(std::make_shared<api::U230ControlDevice>(id)) {}
api::U230Ad9361Report u230_device_capabilities::initializeRf(const api::U230Ad9361Options& options) {
    return initialize_rf(options, std::nullopt);
}
api::U230Ad9361Report u230_device_capabilities::initialize_rf(
    const api::U230Ad9361Options& options, std::optional<api::U230PhysicalMode> mode) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    try {
        const auto result = mode ? _control->initializePhysicalMode(*mode, options)
                                 : _control->initializeAd9361(options);
        ++_generation; _rate=result.sample_rate_hz;
        _pending_time.reset(); _time_request_id=0;
        return result;
    } catch(const api::U230StateError&) {throw;}
      catch(const std::invalid_argument&) {throw;}
      catch(...) {++_generation;_rate=0;_pending_time.reset(); _time_request_id=0;throw;}
}
api::U230RfConfiguration u230_device_capabilities::getRfConfiguration() {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    try {return _control->getRfConfiguration();}
    catch(const api::U230StateError&) {throw;}
    catch(...) {++_generation;_rate=0;_pending_time.reset(); _time_request_id=0;throw;}
}
api::U230RfConfiguration u230_device_capabilities::configureRf(const api::U230RfConfiguration& config) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    try {
        const auto result=_control->configureRf(config);
        ++_generation;
        _rate=result.sample_rate_hz;_pending_time.reset(); _time_request_id=0;
        return result;
    } catch(const api::U230StateError&) {throw;}
      catch(const std::invalid_argument&) {throw;}
      catch(...) {++_generation;_rate=0;_pending_time.reset(); _time_request_id=0;throw;}
}
int32_t u230_device_capabilities::setRxGain(size_t channel, int32_t gain_db) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    return _control->setRxGain(channel, gain_db);
}
uint32_t u230_device_capabilities::setTxAttenuation(size_t channel, uint32_t attenuation_mdB) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    return _control->setTxAttenuation(channel, attenuation_mdB);
}
void u230_device_capabilities::prepareRxRestart() {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    _control->prepareRxRestart();
}
void u230_device_capabilities::enableR1Tx(api::U230R1Route route) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    _control->enableR1Tx(route);
}
void u230_device_capabilities::muteRfTx() {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    _control->muteRfTx();
}
std::string u230_device_capabilities::readGpsRmc()
{
    std::lock_guard<std::mutex> lock(_gps_mutex);
    try {
        // Discard stale bytes accumulated before this request.
        (void)_control->readGpsUart(512, true);
    } catch (const std::system_error& error) {
        if (error.code() == std::errc::operation_not_supported) return {};
        throw;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2200);
    std::string line;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto sample = _control->readGpsUart(32);
        if (sample.overflow || sample.framing_error) return {};
        for (const auto byte : sample.bytes) {
            if (byte == '$') {
                line = "$";
            } else if (byte == '\r' || byte == '\n') {
                if (u230::valid_rmc(line)) return line;
                line.clear();
            } else if (!line.empty() && line.size() < 128) {
                line.push_back(static_cast<char>(byte));
            } else {
                line.clear();
            }
        }
        if (sample.bytes.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return {};
}

api::U230TimeContext u230_device_capabilities::getTimeContext() {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    bool rate_valid = false;
    const auto s = _control->getTimeSnapshotWithRate(rate_valid);
    if (_pending_time && _pending_time->configuration_generation == _generation &&
        s.applied_count == _pending_time->application.applied_count &&
        s.applied_epoch == _pending_time->application.epoch &&
        s.applied_tick == _pending_time->application.target_tick) {
        _pending_time.reset();
    }
    return {s, _generation, _rate, rate_valid && _rate != 0};
}
uint64_t u230_device_capabilities::getTimeLastPps() { return _control->getTimeLastPps(); }
void u230_device_capabilities::setTimeNow(uint64_t tick) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    _control->setTimeNow(tick);
    _pending_time.reset(); _time_request_id=0;
}
api::U230TimePlan u230_device_capabilities::armTimeNextPps(uint64_t tick) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    const auto request=allocate_time_request();
    const api::U230TimePlan plan{_control->armTimeNextPps(tick), _generation, request};
    _time_request_id=request;_pending_time = plan;
    return plan;
}
api::U230TimeSnapshot u230_device_capabilities::waitTimeApplied(const api::U230TimePlan& plan,
        std::chrono::milliseconds timeout, const std::function<bool()>& cancelled) {
    { std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
      if (plan.configuration_generation != _generation || !plan.request_id || plan.request_id != _time_request_id)
          throw std::runtime_error("U230 time plan belongs to an old RF configuration generation or cancelled/superseded request"); }
    // Control's wait releases its transaction lock between snapshots.
    const auto result = _control->waitTimeApplied(plan.application, timeout, cancelled);
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    if (plan.configuration_generation != _generation || !plan.request_id || plan.request_id != _time_request_id)
        throw std::runtime_error("U230 time plan belongs to an old RF configuration generation or cancelled/superseded request");
    (void)getTimeContext();
    return result;
}
void u230_device_capabilities::cancelTimeNextPps() {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    _control->cancelTimeNextPps();
    // If the load won the race, preserve its verified applied record. If it
    // was actually cancelled, revoke the host ticket even for identical re-arm.
    (void)getTimeContext();
    if(_pending_time) {_pending_time.reset();_time_request_id=0;}
}
std::vector<api::U230ClockSource> u230_device_capabilities::getClockSources() { return _control->getClockSources(); }
std::vector<api::U230PpsSource> u230_device_capabilities::getTimeSources() { return _control->getTimeSources(); }
api::U230ClockSource u230_device_capabilities::getClockSource() { return _control->getClockSource(); }
api::U230PpsSource u230_device_capabilities::getTimeSource() { return _control->getTimeSource(); }
uint32_t u230_device_capabilities::setClockSource(api::U230ClockSource source) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    return _control->setClockSource(source);
}
void u230_device_capabilities::setTimeSource(api::U230PpsSource source) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    _control->setTimeSource(source);
}
uint32_t u230_device_capabilities::setSyncSource(const api::U230ReferenceConfig& config, api::U230PpsSource source) {
    std::lock_guard<std::recursive_mutex> lock(_configuration_mutex);
    return _control->setSyncSource(config, source);
}
api::U230ReferenceStatus u230_device_capabilities::getReferenceStatus() { return _control->getReferenceStatus(); }
api::U230ReferenceStatus u230_device_capabilities::waitReferenceLocked(std::chrono::milliseconds timeout,
        const std::function<bool()>& cancelled) { return _control->waitReferenceLocked(timeout, cancelled); }
}}
