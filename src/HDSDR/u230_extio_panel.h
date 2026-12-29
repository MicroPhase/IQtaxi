#pragma once

#define IDD_U230_RX_PANEL 110
#define IDC_U230_LO 111
#define IDC_U230_GAIN 112
#define IDC_U230_RATE 113
#define IDC_U230_BANDWIDTH 114
#define IDC_U230_STATUS 115

#ifndef RC_INVOKED
#include <cstdint>

namespace u230_extio {
struct RxSettings {
    uint64_t lo_hz;
    int gain_db;
    int rate_index;
    uint32_t bandwidth_hz;
};

bool read_settings(RxSettings& settings);
void apply_settings(const RxSettings& settings);
double sample_rate(int index);
void show_panel();
void hide_panel();
}
#endif
