#include "signal.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <stdexcept>

namespace u230::gui {
namespace { constexpr double tau = 6.283185307179586476925; }

bool valid_tones(const ToneSettings& tones, uint32_t rate)
{
    if (!rate) return false;
    for (std::size_t ch = 0; ch < 2; ++ch) {
        if (!std::isfinite(tones.hz[ch]) || std::abs(tones.hz[ch]) >= rate / 2.0 ||
            !std::isfinite(tones.amplitude[ch]) || tones.amplitude[ch] < 0 || tones.amplitude[ch] > 1)
            return false;
    }
    return true;
}

void ToneGenerator::render(Samples& out, std::size_t count, uint32_t rate, const ToneSettings& tones)
{
    if (!valid_tones(tones, rate)) throw std::invalid_argument("Tone must be inside Nyquist; amplitude must be 0..1");
    for (std::size_t ch = 0; ch < 2; ++ch) {
        auto& lane = out[ch];
        lane.resize(2 * count);
        const double omega = tau * tones.hz[ch] / rate;
        if (!tones.enabled[ch]) {
            std::fill(lane.begin(), lane.end(), 0.0f);
        } else {
            const double step_i = std::cos(omega), step_q = std::sin(omega);
            const double a = tones.amplitude[ch];
            double i = a * std::cos(phase_[ch]), q = a * std::sin(phase_[ch]);
            for (std::size_t j = 0; j < 2 * count; j += 2) {
                lane[j] = static_cast<float>(i);
                lane[j+1] = static_cast<float>(q);
                const double next_i = i * step_i - q * step_q;
                q = i * step_q + q * step_i;
                i = next_i;
            }
        }
        phase_[ch] = std::remainder(phase_[ch] + count * omega, tau);
    }
}

Spectrum spectrum(const std::vector<float>& iq, uint32_t rate)
{
    const auto n = iq.size() / 2;
    if (!rate || (iq.size() & 1) || n < 4 || (n & (n - 1)))
        throw std::invalid_argument("FFT requires a power-of-two number of complex samples and a nonzero sample rate");
    std::vector<std::complex<double>> fft(n);
    double sum = 0;
    for (std::size_t i = 0, reversed = 0; i < n; ++i) {
        const auto w = 0.5 - 0.5 * std::cos(tau * i / n); // periodic Hann
        fft[reversed] = w * std::complex<double>(iq[2*i], iq[2*i+1]);
        sum += w;
        for (auto bit = n/2; bit; bit >>= 1) {
            reversed ^= bit;
            if (reversed & bit) break;
        }
    }
    for (std::size_t width = 2; width <= n; width *= 2) {
        const auto step = std::polar(1., -tau / width);
        for (std::size_t i = 0; i < n; i += width) {
            std::complex<double> phase{1., 0.};
            for (std::size_t j = i; j < i + width/2; ++j, phase *= step) {
                const auto b = phase * fft[j+width/2];
                const auto a = fft[j];
                fft[j] = a + b;
                fft[j+width/2] = a - b;
            }
        }
    }
    Spectrum out;
    out.bins_dbfs.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const auto amplitude = std::max(1e-8, std::abs(fft[(i+n/2)%n]) / sum);
        out.bins_dbfs[i] = static_cast<float>(20 * std::log10(amplitude));
    }
    auto median = out.bins_dbfs;
    std::nth_element(median.begin(), median.begin()+n/2, median.end());
    out.noise_dbfs = median[n/2];
    return out;
}

std::optional<Peak> peak_near(const Spectrum& fft, double offset, uint32_t rate, unsigned span)
{
    const auto n = static_cast<long>(fft.bins_dbfs.size());
    if (!n || !rate || !std::isfinite(offset) || offset < -(rate / 2.0) || offset >= rate / 2.0)
        return std::nullopt;
    const auto center = std::lround((offset / rate + 0.5) * n);
    const auto lo = std::max(0L, center - static_cast<long>(span));
    const auto hi = std::min(n-1, center + static_cast<long>(span));
    if (lo > hi) return std::nullopt;
    const auto it = std::max_element(fft.bins_dbfs.begin()+lo, fft.bins_dbfs.begin()+hi+1);
    const auto bin = it - fft.bins_dbfs.begin();
    return Peak{(static_cast<double>(bin)/n - 0.5)*rate, *it};
}

double expected_rx_offset(uint64_t tx_lo, uint64_t rx_lo, double baseband)
{
    return static_cast<double>(tx_lo) - static_cast<double>(rx_lo) + baseband;
}

} // namespace u230::gui
