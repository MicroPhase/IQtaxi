#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace u230::gui {

// Two planar channels, each with interleaved I,Q float components.
using Samples = std::array<std::vector<float>, 2>;
inline constexpr std::size_t fft_size = 4096;
inline constexpr float display_floor_dbfs = -160.0f;

struct ToneSettings {
    std::array<bool, 2> enabled{true, true};
    std::array<double, 2> hz{960000.0, -960000.0};
    std::array<float, 2> amplitude{0.15f, 0.15f};
};

bool valid_tones(const ToneSettings& tones, uint32_t rate);

class ToneGenerator {
public:
    void render(Samples& out, std::size_t count, uint32_t rate, const ToneSettings& tones);
private:
    std::array<double, 2> phase_{};
};

struct Spectrum {
    std::vector<float> bins_dbfs; // FFT-shifted: [-rate/2, rate/2)
    float noise_dbfs = display_floor_dbfs; // median per-bin level, not a calibrated power density
};
struct Peak { double hz; float dbfs; };
Spectrum spectrum(const std::vector<float>& iq, uint32_t rate);
std::optional<Peak> peak_near(const Spectrum& spectrum, double offset_hz, uint32_t rate, unsigned span_bins);
double expected_rx_offset(uint64_t tx_lo_hz, uint64_t rx_lo_hz, double baseband_hz);

} // namespace u230::gui
