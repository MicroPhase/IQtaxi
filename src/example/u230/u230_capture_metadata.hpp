#pragma once
#include "../../driver/U230/u230_channel_mode.hpp"
#include <ostream>
#include <sstream>
#include <stdexcept>

namespace sdr { namespace example {
// The unchanged IQTAXI header does not encode the channel selection or rate.
// Save this session sidecar before receiving any packets. It is a format
// description, not a declaration that capture completed without an error.
inline void write_rx_capture_metadata(std::ostream& out,uint32_t mask,uint32_t rate,uint32_t build) {
    const auto channels=driver::u230::channel_count(mask);
    if(!rate)throw std::invalid_argument("RX capture sample rate must be positive");
    std::ostringstream json;
    json << "{\n  \"schema\": \"u230-iqtaxi-capture-v1\",\n"
         << "  \"direction\": \"rx\",\n  \"packet_headers\": true,\n  \"packet_bytes\": 4096,\n"
         << "  \"channel_mask\": " << mask << ",\n  \"physical_channels\": "
         << (mask==3?"[1, 2]":mask==2?"[2]":"[1]") << ",\n"
         << "  \"sample_rate_hz\": " << rate << ",\n  \"build_id\": " << build << ",\n"
         << "  \"ticks_per_packet\": " << driver::u230::ticks_per_packet(mask) << ",\n"
         << "  \"channels\": " << channels << ",\n  \"sample_format\": \"SC16_LE_IQ\",\n"
         << "  \"timestamp_unit\": \"sample_tick_per_channel\"\n}\n";
    out << json.str();
    out.flush();
    if(!out)throw std::runtime_error("RX capture metadata write failed");
}
}}
