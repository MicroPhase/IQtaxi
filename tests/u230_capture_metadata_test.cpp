#include "../src/example/u230/u230_capture_metadata.hpp"
#include <iostream>
#include <sstream>
#include <stdexcept>
int main() {
    for(uint32_t mask: {1u,2u,3u}) {
        std::ostringstream out;
        sdr::example::write_rx_capture_metadata(out,mask,61440000,0x2052200b);
        const auto json=out.str();
        for(const auto& field: {std::string("\"channel_mask\": ")+std::to_string(mask),
                std::string("\"sample_rate_hz\": 61440000"),
                std::string("\"build_id\": 542253067"),
                std::string("\"direction\": \"rx\""),
                std::string("\"ticks_per_packet\": ")+std::to_string(mask==3?510:1020),
                std::string("\"packet_headers\": true"),
                std::string("\"timestamp_unit\": \"sample_tick_per_channel\""),
                std::string("\"physical_channels\": ")+(mask==3?"[1, 2]":mask==2?"[2]":"[1]")})
            if(json.find(field)==std::string::npos)throw std::runtime_error("missing metadata: "+field);
    }
    std::ostringstream bad;bad.setstate(std::ios::badbit);
    bool rejected=false;
    try{sdr::example::write_rx_capture_metadata(bad,1,61440000,0);}catch(const std::runtime_error&){rejected=true;}
    if(!rejected)throw std::runtime_error("metadata write failure not propagated");
    std::cout<<"PASS_CAPTURE_METADATA all masks, tick units, build, direction and write errors\n";
}
