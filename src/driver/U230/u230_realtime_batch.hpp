#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>

namespace sdr { namespace driver { namespace u230 {

inline bool align_rx_ms()
{
    const auto* value = std::getenv("IQTAXI_U230_RT_RX_ALIGN_MS");
    if (!value || !std::strcmp(value, "0")) return false;
    if (!std::strcmp(value, "1")) return true;
    throw std::invalid_argument("IQTAXI_U230_RT_RX_ALIGN_MS must be 0 or 1");
}

// Optional per-direction limits for timed, reactive streams. A limit must
// never delay the first TX beyond the normal one-subframe batch.
inline unsigned realtime_batch(const char* key, unsigned normal)
{
    const char* value = std::getenv(key);
    if (!value) return normal;
    unsigned limit = 0;
    for (; *value; ++value) {
        if (*value < '0' || *value > '9' || limit > 32)
            throw std::invalid_argument(std::string(key) + " must be 2..32");
        limit = limit * 10 + unsigned(*value - '0');
    }
    if (limit < 2 || limit > 32)
        throw std::invalid_argument(std::string(key) + " must be 2..32");
    return std::min(normal, limit);
}

// Limit sample time added AFTER the first packet of a descriptor is ready.
// DMA lengths must be known before ARM: use the configured sample clock, not
// the host's (scheduler-dependent) completion interval.
inline unsigned realtime_rx_batch(unsigned rate, unsigned packet_ticks, unsigned normal)
{
    const unsigned cap = realtime_batch("IQTAXI_U230_RT_RX_MAX_PACKETS", normal);
    const char* value = std::getenv("IQTAXI_U230_RT_RX_BATCH_US");
    if (!value) return cap;
    unsigned us = 0;
    for (; *value; ++value) {
        if (*value < '0' || *value > '9' || us > 100)
            throw std::invalid_argument("IQTAXI_U230_RT_RX_BATCH_US must be 1..1000");
        us = us * 10 + unsigned(*value - '0');
    }
    if (!us || us > 1000)
        throw std::invalid_argument("IQTAXI_U230_RT_RX_BATCH_US must be 1..1000");
    const unsigned packets = 1 + uint64_t(rate) * us / (1000000ULL * packet_ticks);
    if (packets < 2 && cap > 1)
        throw std::invalid_argument("IQTAXI_U230_RT_RX_BATCH_US too small for two packets at this rate");
    return std::min(cap, packets);
}

}}}
