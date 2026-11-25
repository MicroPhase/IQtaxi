#pragma once

#include <string_view>

namespace sdr { namespace driver { namespace u230 {

inline bool valid_rmc(std::string_view line)
{
    if (line.size() < 13 || line.front() != '$' || line.substr(3, 4) != "RMC,") return false;
    const auto end = line.find('*');
    if (end != line.size() - 3) return false;
    const auto hex = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    const auto hi = hex(line[end + 1]), lo = hex(line[end + 2]);
    if (hi < 0 || lo < 0) return false;
    unsigned sum = 0;
    for (size_t i = 1; i < end; ++i) sum ^= static_cast<unsigned char>(line[i]);
    return sum == static_cast<unsigned>(16 * hi + lo);
}

}}}
