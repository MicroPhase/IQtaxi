#include "signal.hpp"
#include <cmath>
#include <iostream>
#include <stdexcept>

using namespace u230::gui;
void check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }

int main() try {
    constexpr unsigned rate = 15360000;
    constexpr size_t n = 4096;
    ToneSettings tone;
    ToneGenerator switched, reference;
    Samples a, b;
    for (const unsigned mask : {3, 2, 0, 1, 3}) {
        tone.enabled = {bool(mask & 1), bool(mask & 2)};
        switched.render(a, n, rate, tone);
        auto always = tone;
        always.enabled = {true, true};
        reference.render(b, n, rate, always);
        for (size_t ch = 0; ch < 2; ++ch) {
            check(a[ch].size() == 2*n, "2R2T layout changed");
            if (tone.enabled[ch]) check(a[ch] == b[ch], "active samples changed or phase reset on mute");
            else for (auto x : a[ch]) check(x == 0.0f, "muted I/Q not zero");
        }
    }
    for (size_t ch = 0; ch < 2; ++ch) {
        const auto fft = spectrum(a[ch], rate);
        const auto p = peak_near(fft, tone.hz[ch], rate, 2);
        check(p && std::abs(p->hz - tone.hz[ch]) < 1, "FFT has wrong signed frequency");
        check(std::abs(p->dbfs - 20*std::log10(tone.amplitude[ch])) < 0.02, "FFT dBFS normalization");
        check(p->dbfs - fft.noise_dbfs > 60, "FFT noise floor not distinct from tone");
        check(!peak_near(fft, rate / 2., rate, 2), "out-of-band positive Nyquist marker");
    }
    check(expected_rx_offset(1851000000, 1850000000, -960000) == 40000, "LO shift wrong");
    auto invalid = tone;
    invalid.hz[0] = rate/2.;
    check(!valid_tones(invalid, rate), "accepted out of band tone");
    check(!valid_tones(tone, 0), "accepted zero sample rate");
    check(spectrum(std::vector<float>(2*n), rate).noise_dbfs == -160.f, "finite mute floor");
    std::cout << "PASS fixed 2R2T, all TX mute combinations, phase, FFT, RF offset\n";
    return 0;
} catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
