#ifndef SDR_API_U230_CONTROL_DEVICE_HPP
#define SDR_API_U230_CONTROL_DEVICE_HPP

#include <cstdint>
#include "U230Ad9361.hpp"
#include "U230RxStream.hpp"
#include "U230RxStreamer.hpp"
#include "U230TxStream.hpp"
#include "U230Time.hpp"
#include "U230Reference.hpp"
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <string>
#include "U230StreamCapabilities.hpp"
#include <vector>

namespace sdr { namespace api {

struct U230ControlInfo {
    uint32_t build_id = 0;
    uint32_t capabilities = 0;
};

// Access/lease failures are distinguishable from errors after an endpoint
// was opened (e.g. ENODEV during DMA is a transport failure, not discovery).
class U230AccessError : public std::system_error {
public:
    U230AccessError(int error, const std::string& message)
        : std::system_error(error, std::generic_category(), message) {}
};

// Rejected before applying a requested RF change (busy/armed/not initialized).
class U230StateError : public std::runtime_error {
public:
    explicit U230StateError(const std::string& message) : std::runtime_error(message) {}
};

class U230RemoteError : public std::runtime_error {
public:
    U230RemoteError(uint16_t status, const std::string& message)
        : std::runtime_error(message), _status(status) {}
    uint16_t status() const noexcept { return _status; }
private:
    uint16_t _status;
};

// DMA safety only: not a radio graceful-STOP/EOB or TX-played report.
struct U230DmaRingStatus {
    uint32_t generation = 0;
    uint32_t hardware_status = 0;
    bool dma_settled = false;
};

enum class U230FlashRead : uint8_t { Jedec = 1, Sfdp, Address24, Address32 };

struct U230RxRecoveryReport {
    uint32_t status_before = 0;
    uint32_t error_code = 0;
    uint64_t first_error_tick = 0;
    uint32_t pending_packets = 0;
};

struct U230FlashRegion { uint32_t start = 0, limit = 0; }; // Exclusive limit.
struct U230GpsUart {
    std::vector<uint8_t> bytes;
    bool overflow = false, framing_error = false;
    std::optional<uint32_t> pins; // bit 0 UART line, bit 1 RESET_N level or drive command.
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
    // Read-only capability audit, not readiness or a safe-stop guarantee.
    U230StreamCapabilities getStreamCapabilities();
    // Additive low-level ring ABI. Old driver/bit fails closed. RX/TX direction
    // is independent; a stale generation cannot stop a replacement ring.
    U230DmaRingStatus getDmaRingStatus(bool transmit);
    U230DmaRingStatus cancelDmaRing(bool transmit, uint32_t generation,
                                  std::chrono::milliseconds timeout);
    // Explicit sample-discarding TX ABORT, NOT graceful EOB. Waits for actual
    // DAC-boundary halt; a stopped link clock cannot ACK. Does not reset the
    // queue or release DMA. Halt -> cancelDmaRing -> settle -> FLUSH is required.
    void abortTxAtDacBoundary(std::chrono::milliseconds timeout);
    // Linux, explicit RX FAULT recovery. Discards old RX data after DMA
    // settlement; does not restart the stream or change TX, RF or time.
    // If the FPGA ACK times out, retry on this handle to observe completion.
    U230RxRecoveryReport recoverRx(std::chrono::milliseconds timeout = std::chrono::milliseconds(1000));
    // Verify both streams are safe for restart, recovering a known RX fault first.
    void prepareRxRestart();

    // Holds exclusive control for the complete no-OS init + four-component PN validation.
    U230Ad9361Report initializePhysicalMode(U230PhysicalMode, const U230Ad9361Options&);
    U230Ad9361Report initializeAd9361(const U230Ad9361Options& options = {});
    // Bench only. RX1/TX1 PN loopback at 61.44 MS/s, then reinitialize and
    // PN-check 2R2T at the same rate before returning. No host IQ transfer.
    // Optional 2x experiment checks the digital link only, never enables streaming.
    void probePhysical1R1T(bool double_rate = false);
    // Exclusive R1 diagnostic image only: PN, finite timed SC16 RX, then RF restore.
    U230RxStreamReport probePhysical1R1TRx();
    // Exclusive while idle. Disables BIST/loopback, selects real ADC and
    // DMA/zero DAC sources, sets ports/manual gain/attenuation and verifies reads.
    U230RfStreamReport configureRfStream(const U230RfStreamOptions& options = {});
    // Small LO changes can be applied to healthy active streams. Rate changes
    // and recalibration require drained queues and no armed PPS load.
    U230RfConfiguration getRfConfiguration();
    U230RfConfiguration configureRf(const U230RfConfiguration&);
    // Keep the active-stream restrictions even during public TX prefill.
    U230RfConfiguration tuneRfWithActiveStream(const U230RfConfiguration&);
    // Single-channel manual gain update; does not restart a healthy IQ stream.
    int32_t setRxGain(size_t channel, int32_t gain_db);
    uint32_t setTxAttenuation(size_t channel, uint32_t attenuation_mdB);
    // Select DAC zero and maximum attenuation after both stream calls return.
    void muteRfTx();
    void enableR1Tx(U230R1Route route);
    // Bounded RX0 only, AD9361 remains 2R2T. Returns complete IQTAXI wire packets.
    // Call after initializeAd9361; serializes RF control and ch1 capture in this session.
    // A failed DMA poisons further IQ operations; timeout does not cancel hardware.
    std::vector<uint8_t> captureRx0(uint32_t samples, uint32_t packet_bytes = 4096,
                                  uint32_t sample_rate_hz = 61440000);
    // ABI v2: physical AD9361/LVDS stays 2R2T. mask 1=RX1/TX1,
    // 2=RX2/TX2, 3=both; concurrent directions must match mask and rate.
    // Mode changes require both directions idle, all DMA drained and rings closed.
    // Joining an active matching peer does not rewrite its mode. Legacy images
    // support 1/3 only; mask 2 requires paired and CH1-only capability bits.
    // RX headers carry source sample ticks, NOT host DMA completion times.
    // One session, repeated mapped SG DMA; failures isolate IQ (reads allowed).
    U230RxStreamReport receiveRxStream(const U230RxStreamOptions& options,
                                      const U230RxPacketConsumer& consume = {});
    // packet_count must be zero. The receive thread polls a nonblocking stop
    // predicate without holding the control lock, then drains complete packets.
    U230RxStreamReport receiveRxUntilStopped(const U230RxStreamOptions& options,
                                            const std::function<bool()>& should_stop,
                                            std::chrono::milliseconds stop_timeout,
                                            const U230RxPacketConsumer& consume = {});
    // on_armed runs on the receiving thread after the source ACK. It must
    // return promptly and must not call back into the device.
    U230RxStreamReport receiveRxUntilStopped(const U230RxStreamOptions& options,
                                            const std::function<bool()>& should_stop,
                                            std::chrono::milliseconds stop_timeout,
                                            const U230RxPacketConsumer& consume,
                                            const std::function<void()>& on_armed);
    // Like receiveRxUntilStopped, with the timebase captured in the same
    // control transaction as ARM. The callback runs after the source ACK.
    U230RxStreamReport receiveRxUntilStoppedWithTimebase(const U230RxStreamOptions& options,
        const std::function<bool()>& should_stop, std::chrono::milliseconds stop_timeout,
        const U230RxPacketConsumer& consume, const std::function<void(U230RxTimebase)>& on_armed);
    // Timed finite continuous TX; can run concurrently with receiveRxStream.
    // Before calling, select ADI DAC user source and configure RF sample rate.
    // first_tick schedules the link-domain DAC USER boundary (not RF antenna
    // time). Tick increments once per sample per channel, independent of mask.
    // Sessions crossing uint64 tick wrap / host clock horizon are rejected.
    // A timeout does not cancel in-flight DMA; do not reuse uncertain buffers.
    U230TxStreamReport transmitTxStream(const U230TxStreamOptions& options,
                                       const U230TxPayloadProducer& produce);
    // U230-only, full IQ packets. Requires packet_count=0, queued DMA, and
    // FPGA ordered EOB support. A true stop predicate seals this invocation;
    // it is sampled before SUBMIT, not while a producer callback is running.
    // Before first launch STOP can return zero samples. Once launched it
    // drains accepted packets in timestamp order. The report excludes EOB
    // from bytes/packets but includes the EOB request in dma_count.
    U230TxStreamReport transmitTxUntilStopped(const U230TxStreamOptions& options,
                                             const std::function<bool()>& should_stop,
                                             std::chrono::milliseconds stop_timeout,
                                             const U230TxPayloadProducer& produce);
    // Submit every complete packet returned by source, including a short final
    // DMA batch, then verify playback through EOB. Closing before launch still
    // plays the queued packets at their scheduled ticks. Empty input starts no
    // playback. The settlement timeout runs from the first false source return
    // and includes any remaining scheduled lead time.
    U230TxStreamReport transmitTxUntilDrained(const U230TxStreamOptions& options,
                                             std::chrono::milliseconds settle_timeout,
                                             const U230TxPacketSource& source);
    // Device-time ABI 1 required (older bitstreams reject explicitly).
    // Snapshot is legal during streaming; mutations require both directions
    // stopped, drained and flushed. Selection defaults to Disabled after reset.
    U230TimeSnapshot getTimeSnapshot();
    U230TimeSnapshot getTimeSnapshotWithRate(bool& rate_valid);
    // Configured AD9361 rate, without a full RF register read on the TX deadline.
    uint32_t getStreamSampleRate();
    uint64_t getTimeNow();
    uint64_t getTimeLastPps(); // throws until selected source has an event
    void setTimeNow(uint64_t tick);
    // Returns after ARMED ACK, never waits for a physical PPS. No PPS means
    // it stays armed and blocks stream starts until apply or explicit cancel.
    void setTimeNextPps(uint64_t tick);
    void cancelTimeNextPps(); // cannot undo a time load already applied
    void setPpsSource(U230PpsSource source);
    // Reference ABI1. Combined commit is hardware interlocked and waits for
    // clock and time-source mailbox ACKs; ACK does not mean frequency lock.
    std::vector<U230ClockSource> getClockSources();
    std::vector<U230PpsSource> getTimeSources();
    U230ClockSource getClockSource();
    U230PpsSource getTimeSource();
    // While idle, select the reference and reload the current device tick
    // into the new epoch. Keeps the PPS source and returns the reference
    // generation. Use getReferenceStatus() to check lock separately.
    uint32_t setClockSource(U230ClockSource source);
    void setTimeSource(U230PpsSource source);
    uint32_t setSyncSource(const U230ReferenceConfig& config, U230PpsSource time_source);
    U230ReferenceStatus getReferenceStatus();
    U230ReferenceStatus waitReferenceLocked(std::chrono::milliseconds timeout,
                                          const std::function<bool()>& cancelled = {});
    // Returns a persistent application token; ordinary later PPS events do not
    // overwrite it. A superseding explicit time load invalidates an older token.
    U230TimeToken armTimeNextPps(uint64_t tick);
    U230TimeSnapshot waitTimeApplied(const U230TimeToken& token, std::chrono::milliseconds timeout,
                                     const std::function<bool()>& cancelled = {});
    uint32_t peek(uint32_t byte_address);
    void poke(uint32_t byte_address, uint32_t value);
    uint8_t readSpi8(uint16_t address);
    void writeSpi8(uint16_t address, uint8_t value);
    // Read up to 4096 bytes through maintenance DMA channel 2 (board CSR ABI 3).
    std::vector<uint8_t> readFlash(U230FlashRead operation, uint32_t address, uint32_t length);

    U230FlashRegion getFlashWriteRegion();
    // Erases affected sectors, pads the final sector with FF and verifies every byte.
    void programFlash(uint32_t address, const std::vector<uint8_t>& image);
    U230GpsUart readGpsUart(size_t max_bytes = 64, bool clear_errors = false);

    uint32_t readAxi32(uint32_t byte_address);
    void writeAxi32(uint32_t byte_address, uint32_t value);

private:
    class Impl;
    std::unique_ptr<Impl> _impl;
};

}} // namespace sdr::api

#endif
