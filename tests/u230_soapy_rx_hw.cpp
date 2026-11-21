// Opt-in real board check. Run against the freshly built U230 Soapy module.
#include <SoapySDR/Device.hpp>
#include <SoapySDR/Errors.h>
#include <SoapySDR/Formats.hpp>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

static void check(bool ok, const char* detail)
{
    if (!ok) throw std::runtime_error(detail);
}

int main(int argc, char** argv)
try {
    constexpr int rx = SOAPY_SDR_RX;
    const SoapySDR::Kwargs args{{"driver", "U230_PCIE"}, {"device", "U230"},
                                {"addr", argc > 1 ? argv[1] : "0"}};
    const auto found = SoapySDR::Device::enumerate(args);
    check(found.size() == 1, "U230 not discovered");
    auto bad = args;
    bad["device"] = "M300";
    check(SoapySDR::Device::enumerate(bad).empty(), "wrong product matched");
    const auto unmake = [](SoapySDR::Device* d) { SoapySDR::Device::unmake(d); };
    std::unique_ptr<SoapySDR::Device, decltype(unmake)> device(SoapySDR::Device::make(found.front()), unmake);
    check(device && device->getNumChannels(rx) == 2 && device->getNumChannels(SOAPY_SDR_TX) == 0,
          "wrong U230 direction/channel capability");
    const auto rate = device->getSampleRate(rx, 0);
    check(rate == 4000000, "unexpected initial rate");
    device->setFrequency(rx, 0, 100000000);
    check(device->getFrequency(rx, 1) == 100000000, "RX LO is not shared");
    device->setGain(rx, 1, 22);
    check(device->getGain(rx, 1) == 22, "second channel gain was not set");

    for (const auto& channels : std::array<std::vector<size_t>,3>{{{0}, {1}, {0,1}}}) {
        for (const auto* format : {SOAPY_SDR_CS16, SOAPY_SDR_CF32}) {
            const bool floats = std::string(format) == SOAPY_SDR_CF32;
            auto* stream = device->setupStream(rx, format, channels);
            check(device->getStreamMTU(stream) == 1020 / channels.size(), "wrong U230 MTU");
            check(device->activateStream(stream, SOAPY_SDR_HAS_TIME, 1, 0) == SOAPY_SDR_NOT_SUPPORTED,
                  "unsupported timed activation accepted");
            check(device->activateStream(stream, 0, 0, 123) == SOAPY_SDR_NOT_SUPPORTED,
                  "unsupported finite activation accepted");
            std::array<std::array<int16_t,2054>,2> integers{};
            std::array<std::array<float,2054>,2> real{};
            void* buffers[2];
            for (size_t c = 0; c < 2; ++c)
                buffers[c] = floats ? static_cast<void*>(real[c].data()) : integers[c].data();
            for (int pass = 0; pass < 2; ++pass) {
                check(device->activateStream(stream) == 0, "RX activate failed");
                int total = 0;
                long long expected = 0;
                while (total < 50000) {
                    int flags = 0;
                    long long time = 0;
                    const int count = device->readStream(stream, buffers, 1027, flags, time, 500000);
                    if (count <= 0) throw std::runtime_error("readStream: " + std::string(SoapySDR_errToStr(count)));
                    check(count <= 1027 && flags == SOAPY_SDR_HAS_TIME, "bad count or flags");
                    check(!total || time == expected, "timestamps skip across partial buffers");
                    expected = time + static_cast<long long>(count * 250);
                    for (size_t c = 0; c < channels.size(); ++c) {
                        for (int n = 0; n < 2 * count; ++n) {
                            if (floats)
                                check(std::isfinite(real[c][n]) && real[c][n] >= -1 && real[c][n] < 1,
                                      "CF32 outside ADC range");
                            else
                                check(integers[c][n] >= -2048 && integers[c][n] < 2048,
                                      "CS16 outside ADC range");
                        }
                    }
                    total += count;
                }
                if (channels.front() == 0 && channels.size() == 1 && floats && pass) {
                    device->setFrequency(rx, 0, 101000000);
                    const auto lo = device->getFrequency(rx, 1);
                    check(std::abs(lo - 101000000) <= 2 && lo == device->getFrequency(rx, 0),
                          "active RX retune did not apply shared LO");
                    int flags = 0;
                    long long time = 0;
                    check(device->readStream(stream, buffers, 1027, flags, time, 500000) > 0 &&
                          flags == SOAPY_SDR_HAS_TIME && time >= expected,
                          "active RX retune did not resume with a fresh data epoch");
                    std::cout << "PASS active RX retune requested=101000000 actual="
                              << static_cast<uint64_t>(lo) << " Hz\n";
                }
                if (!pass) check(device->deactivateStream(stream) == 0, "RX STOP failed");
                std::cout << "PASS mask=" << (channels.size() == 2 ? 3 : 1 << channels.front())
                          << " format=" << format << " pass=" << pass << " samples_per_channel=" << total << '\n';
            }
            device->closeStream(stream); // While running during the second pass.
        }
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
}
