#include "session.hpp"
#include "imgui.h"
#ifdef _WIN32
#include "../windows/desktop.hpp"
#else
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include <GLFW/glfw3.h>
#endif
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cstdint>
#include <string>

namespace {
using namespace u230::gui;
using Clock = std::chrono::steady_clock;
constexpr auto trace1 = IM_COL32(84, 211, 243, 255);
constexpr auto trace2 = IM_COL32(255, 184, 96, 255);
constexpr auto grid = IM_COL32(55, 68, 81, 210);
constexpr auto dim = IM_COL32(21, 29, 40, 255);
constexpr auto marker = IM_COL32(226, 143, 248, 210);
constexpr ImVec4 accent{0.37f, 0.83f, 0.97f, 1.0f};
constexpr ImVec4 good{0.46f, 0.87f, 0.66f, 1.0f};
constexpr ImVec4 quiet{0.62f, 0.70f, 0.77f, 1.0f};
constexpr ImVec4 warn{1.0f, 0.72f, 0.35f, 1.0f};

unsigned long long ull(uint64_t value) { return static_cast<unsigned long long>(value); }

struct Plot {
    ImDrawList* draw;
    ImVec2 origin;
    float width, height;
    Plot(float h, bool axes = false) : draw(ImGui::GetWindowDrawList()),
        origin(ImGui::GetCursorScreenPos()), height(h)
    {
        const float margin = axes ? 50.f : 0.f;
        width = std::max(40.f, ImGui::GetContentRegionAvail().x - margin - (axes ? 37.f : 0.f));
        ImGui::Dummy(ImVec2(width + margin + (axes ? 37.f : 0.f), height + (axes ? 24.f : 0.f)));
        origin.x += margin;
        draw->AddRectFilled(origin, point(1, 0), dim, 5);
        for (int k = 0; k <= 4; ++k) {
            line(k / 4.f, 0, k / 4.f, 1, grid);
            line(0, k / 4.f, 1, k / 4.f, grid);
        }
    }
    void spectrum_axes(uint64_t lo, uint32_t rate) const
    {
        const auto ink = ImGui::ColorConvertFloat4ToU32(quiet);
        char label[32];
        for (int k = 0; k <= 4; ++k) {
            const auto f = k / 4.f;
            auto p = point(0, f);
            std::snprintf(label, sizeof label, "%d", -120 + k * 30);
            draw->AddText({p.x - ImGui::CalcTextSize(label).x - 9,
                           p.y - ImGui::GetFontSize() / 2}, ink, label);
            p = point(f, 0);
            std::snprintf(label, sizeof label, "%.3f", (lo + (f - 0.5) * rate) / 1e6);
            draw->AddText({p.x - ImGui::CalcTextSize(label).x / 2, p.y + 4}, ink, label);
        }
    }
    ImVec2 point(float x, float y) const { return {origin.x+x*width, origin.y+(1.f-y)*height}; }
    void line(float x, float y, float x2, float y2, ImU32 color, float thick = 1.f) const
    {
        draw->AddLine(point(x, y), point(x2, y2), color, thick);
    }
};

void wave(const std::vector<float>& iq, uint32_t rate, float height)
{
    Plot p(height);
    const std::size_t n = std::min<std::size_t>(iq.size() / 2, 256);
    float full_scale = 0.005f;
    for (std::size_t j = 0; j < 2 * n; ++j) full_scale = std::max(full_scale, std::abs(iq[j]));
    auto y = [&](float x) { return std::clamp(0.5f + 0.48f*x/full_scale, 0.f, 1.f); };
    if (n > 1) for (std::size_t j = 1; j < n; ++j) {
        const auto x0 = static_cast<float>(j-1)/(n-1), x1 = static_cast<float>(j)/(n-1);
        p.line(x0, y(iq[2*j-2]), x1, y(iq[2*j]), trace1);
        p.line(x0, y(iq[2*j-1]), x1, y(iq[2*j+1]), trace2);
    }
    if (rate) ImGui::TextColored(quiet, "I cyan / Q amber  |  %.2f us  |  +/- %.3f FS", n*1e6/rate, full_scale);
}

void spectrum_trace(const Plot& plot, const std::vector<float>& bins, ImU32 color)
{
    const auto columns = std::min(bins.size(), static_cast<std::size_t>(plot.width));
    if (columns < 2) return;
    float last = 0;
    for (std::size_t x = 0; x < columns; ++x) {
        const auto v = *std::max_element(bins.begin() + x*bins.size()/columns,
                                        bins.begin() + (x+1)*bins.size()/columns);
        const auto y = std::clamp((v + 120.f) / 120.f, 0.f, 1.f);
        if (x) plot.line(float(x-1)/(columns-1), last, float(x)/(columns-1), y, color);
        last = y;
    }
}

bool comparable(const Rf& a, const Rf& b)
{
    return a.sample_rate_hz == b.sample_rate_hz && a.rx_lo_hz == b.rx_lo_hz &&
           a.rx_bandwidth_hz == b.rx_bandwidth_hz && a.rx_port == b.rx_port && a.rx_gain_db == b.rx_gain_db;
}

// Keep the text while editing, then return to the actual device value once
// the command completes. Enter and focus loss both commit; Escape cancels.
struct NumberEdit {
    char text[32]{};
    bool active = false;

    std::optional<double> draw(double value, const char* format, std::string& error)
    {
        if (!active) std::snprintf(text, sizeof text, format, value);
        const bool entered = ImGui::InputText("##value", text, sizeof text,
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
        const bool finished = entered || ImGui::IsItemDeactivatedAfterEdit();
        active = ImGui::IsItemActive();
        if (!finished) return {};
        char* end = nullptr;
        const double result = std::strtod(text, &end);
        if (end == text || *end || !std::isfinite(result)) {
            error = "Enter a valid number";
            return {};
        }
        return result;
    }
};

enum Field {rate, rx_lo, tx_lo, rx_bw, tx_bw, n_rf_fields};
struct RadioField {
    const char* label;
    double min, max;
    uint64_t step_hz;
};
constexpr RadioField radio_fields[] = {
    {"Sample rate (MS/s)", 2.083333, 61.44, 1},
    {"RX center (MHz)", 70, 6000, 2}, {"TX center (MHz)", 47, 6000, 2},
    {"RX bandwidth (MHz)", 0.2, 56, 1}, {"TX bandwidth (MHz)", 0.2, 56, 1},
};

struct Panel {
    Rf initial = default_rf();
    ToneSettings tones;
    std::array<NumberEdit, n_rf_fields> tuning;
    // RX gain, TX attenuation, offset and amplitude for each physical lane.
    std::array<std::array<NumberEdit, 4>, 2> lanes;
    std::shared_ptr<const Frame> baseline;
    std::string input_error;

    void command(Session& session, Action action, const Rf& rf, unsigned ch = 0)
    {
        input_error.clear();
        if (!session.submit(action, rf, ch)) input_error = "Another device operation is in progress";
    }

    bool editing() const
    {
        for (const auto& field : tuning) if (field.active) return true;
        for (const auto& lane : lanes) for (const auto& field : lane) if (field.active) return true;
        return false;
    }

    void toolbar(Session& session, const State& s)
    {
        ImGui::PushFont(nullptr, 25.f);
        ImGui::TextUnformatted("U230");
        ImGui::PopFont();
        ImGui::SameLine(0, 14);
        ImGui::TextColored(quiet, "IQTAXI  /  Radio console");
        ImGui::SameLine(0, 22);
#ifdef _WIN32
        constexpr auto transport = "WINDOWS PCIE";
#else
        constexpr auto transport = "LINUX PCIE";
#endif
        ImGui::TextColored(s.mock ? warn : accent, "%s", s.mock ? "SIMULATION" : transport);
        ImGui::Spacing();
        ImGui::BeginDisabled(s.busy);
        if (!s.connected) {
            // Commit a pending edit before using these values to open the board.
            if (ImGui::Button(s.mock ? "Connect simulator" : "Connect U230") && !editing())
                command(session, Action::connect, initial);
        } else {
            if (ImGui::Button("Disconnect")) command(session, Action::disconnect, s.applied);
            ImGui::SameLine();
            if (ImGui::Button(s.rx ? "Stop RX" : "Start RX"))
                command(session, s.rx ? Action::stop_rx : Action::start_rx, s.applied);
            ImGui::SameLine();
            if (s.tx) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.56f, 0.24f, 0.18f, 1.f));
                if (ImGui::Button("Stop TX")) command(session, Action::stop_tx, s.applied);
                ImGui::PopStyleColor();
            } else {
                ImGui::BeginDisabled(!s.rf_known);
                if (ImGui::Button(s.mock ? "Start simulated TX" : "Start RF TX") && !editing()) {
                    if (s.mock) command(session, Action::start_tx, s.applied);
                    else ImGui::OpenPopup("Enable RF output?");
                }
                ImGui::EndDisabled();
            }
        }
        ImGui::EndDisabled();
        ImGui::SameLine(0, 20);
        ImGui::TextColored(s.connected ? good : quiet, "%s", s.status.c_str());
        ImGui::SameLine(0, 15);
        ImGui::TextColored(!s.rf_known || s.applied.tx_enabled ? warn : quiet, "%s",
            s.busy ? "RF state pending" : !s.rf_known ? "RF TX unverified" :
            s.applied.tx_enabled ? (s.mock ? "Simulated TX active" : "RF TX ON") : "RF TX OFF");
        if (ImGui::BeginPopupModal("Enable RF output?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Use a terminated or properly attenuated test connection.\nThis enables the physical TX outputs.");
            if (ImGui::Button("Enable TX")) {
                command(session, Action::start_tx, s.applied);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
        }
        ImGui::PushTextWrapPos();
        if (s.busy) ImGui::TextColored(accent, "%s", s.reconfiguring ? "Applying RF settings..." : "Device operation in progress...");
        else if (!s.error.empty()) {
            ImGui::TextColored(warn, "%s", s.error.c_str());
            if (!s.notice.empty()) ImGui::TextColored(quiet, "%s", s.notice.c_str());
        }
        else if (!input_error.empty()) ImGui::TextColored(warn, "%s", input_error.c_str());
        else ImGui::TextColored(quiet, "%s", s.notice.empty() ? "Two RX lanes / two TX lanes" : s.notice.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Separator();
    }

    void set_rf(Session& session, const State& s, const Rf& rf)
    {
        if (s.connected) command(session, Action::apply, rf);
        else { initial = rf; input_error.clear(); }
    }

    std::optional<double> numeric_row(const char* label, NumberEdit& edit, double value, const char* format)
    {
        ImGui::PushID(label);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(172);
        ImGui::SetNextItemWidth(-1);
        const auto result = edit.draw(value, format, input_error);
        ImGui::PopID();
        return result;
    }

    void controls(Session& session, const State& s)
    {
        const Rf rf = s.connected ? s.applied : initial;
        ImGui::SeparatorText("RF frontend");
        ImGui::TextColored(quiet, "%s", s.connected ? "Hardware readback / edit to tune" : "Initial settings / before connect");
        ImGui::TextWrapped("Enter or Tab to apply a field. Clock, filter and some LO changes may briefly interrupt IQ.");
        ImGui::Spacing();
        ImGui::BeginDisabled(s.busy || (s.connected && !s.rf_known));
        const std::array<uint64_t, n_rf_fields> values{rf.sample_rate_hz, rf.rx_lo_hz, rf.tx_lo_hz,
                                                      rf.rx_bandwidth_hz, rf.tx_bandwidth_hz};
        for (unsigned i = 0; i < values.size(); ++i) {
            const auto& f = radio_fields[i];
            const auto value = numeric_row(f.label, tuning[i], values[i] / 1e6, "%.6f");
            if (!value) continue;
            if (*value < f.min || *value > f.max) { input_error = std::string(f.label) + ": value out of range"; continue; }
            const auto hz = static_cast<uint64_t>(std::llround(*value * 1e6 / f.step_hz)) * f.step_hz;
            if (hz == values[i]) continue;
            auto next = rf;
            switch (i) {
            case rate: next.sample_rate_hz = static_cast<uint32_t>(std::max<uint64_t>(2083334, hz)); break;
            case rx_lo: next.rx_lo_hz = hz; break;
            case tx_lo: next.tx_lo_hz = hz; break;
            case rx_bw: next.rx_bandwidth_hz = static_cast<uint32_t>(hz); break;
            case tx_bw: next.tx_bandwidth_hz = static_cast<uint32_t>(hz); break;
            }
            set_rf(session, s, next);
        }
        // Avoid moving the physical RF ports while transmitting.
        ImGui::BeginDisabled(s.tx);
        for (unsigned i = 0; i < 2; ++i) {
            ImGui::PushID(static_cast<int>(i));
            ImGui::AlignTextToFramePadding(); ImGui::TextUnformatted(i ? "TX port" : "RX port");
            ImGui::SameLine(172); ImGui::SetNextItemWidth(-1);
            int port = static_cast<int>(i ? rf.tx_port : rf.rx_port);
            if (ImGui::Combo("##rf_port", &port, i ? "A\0B\0" : "A\0B\0C\0")) {
                auto next = rf;
                (i ? next.tx_port : next.rx_port) = static_cast<uint32_t>(port);
                set_rf(session, s, next);
            }
            ImGui::PopID();
        }
        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::Spacing();
        ImGui::SeparatorText("Channel controls");
        ImGui::BeginDisabled(s.busy || (s.connected && !s.rf_known));
        if (ImGui::BeginTabBar("Channels")) {
            for (unsigned ch = 0; ch < 2; ++ch) {
                if (ImGui::BeginTabItem(ch ? "Channel 2" : "Channel 1")) {
                    for (auto& field : lanes[1 - ch]) field.active = false;
                    ImGui::PushID(static_cast<int>(ch));
                    channel(session, s, rf, ch);
                    ImGui::PopID();
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }
        ImGui::EndDisabled();
    }

    void channel(Session& session, const State& s, const Rf& rf, unsigned ch)
    {
        if (const auto v = numeric_row("RX gain (dB)", lanes[ch][0], rf.rx_gain_db[ch], "%.0f")) {
            if (*v < -3 || *v > 73) input_error = "RX gain is outside the supported range";
            else {
                auto next = rf;
                next.rx_gain_db[ch] = static_cast<int32_t>(std::lround(*v));
                if (next.rx_gain_db[ch] != rf.rx_gain_db[ch]) {
                    if (s.connected) command(session, Action::rx_gain, next, ch);
                    else { initial = next; input_error.clear(); }
                }
            }
        }
        if (const auto v = numeric_row("TX attenuation (dB)", lanes[ch][1], rf.tx_attenuation_mdB[ch] / 1000., "%.2f")) {
            if (*v < 0 || *v > 89.75) input_error = "TX attenuation must be 0 to 89.75 dB";
            else {
                auto next = rf;
                next.tx_attenuation_mdB[ch] = static_cast<uint32_t>(std::lround(*v * 4.)) * 250;
                if (next.tx_attenuation_mdB[ch] != rf.tx_attenuation_mdB[ch]) {
                    if (s.connected) command(session, Action::tx_attenuation, next, ch);
                    else { initial = next; input_error.clear(); }
                }
            }
        }
        ImGui::Spacing();
        auto next = tones;
        bool dirty = ImGui::Checkbox("Test tone enabled", &next.enabled[ch]);
        ImGui::TextColored(quiet, "Off = zero I/Q, not RF mute");
        if (const auto v = numeric_row("Tone offset (kHz)", lanes[ch][2], tones.hz[ch] / 1000., "%.3f")) {
            next.hz[ch] = *v * 1000.; dirty = true;
        }
        if (const auto v = numeric_row("Tone amplitude (FS)", lanes[ch][3], tones.amplitude[ch], "%.3f")) {
            next.amplitude[ch] = static_cast<float>(*v); dirty = true;
        }
        if (dirty) {
            if (valid_tones(next, rf.sample_rate_hz) && session.set_tones(next)) {
                tones = next; input_error.clear();
            } else {
                auto fallback = tones;
                fallback.enabled[ch] &= next.enabled[ch];
                if (session.set_tones(fallback)) tones = fallback;
                input_error = "Tone must be inside Nyquist and amplitude within 0 to 1";
            }
        }
    }

    void spectrum_tab(const State& s)
    {
        const auto& frame = s.rx_frame;
        ImGui::BeginDisabled(s.busy || !frame || !s.rf_known || s.applied.tx_enabled);
        if (ImGui::Button("Capture TX-off reference")) baseline = frame;
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextColored(quiet, "%s", baseline ? "Reference saved" : "No reference");
        ImGui::Spacing();
        if (s.reconfiguring || !frame) { ImGui::TextDisabled("Waiting for RX spectrum"); return; }
        const auto rate = frame->rf.sample_rate_hz;
        const auto& marker_tones = s.tx_frame ? s.tx_frame->tones : tones;
        const auto height = std::clamp((ImGui::GetContentRegionAvail().y - 205.f) / 2, 104.f, 450.f);
        for (unsigned ch = 0; ch < 2; ++ch) {
            ImGui::PushID(static_cast<int>(ch));
            ImGui::TextColored(ch ? good : accent, "RX%u", ch + 1);
            ImGui::SameLine();
            ImGui::TextDisabled("dBFS  /  MHz    Median %.1f dBFS/bin", frame->fft[ch].noise_dbfs);
            const Plot p(height, true);
            p.spectrum_axes(frame->rf.rx_lo_hz, rate);
            if (baseline) spectrum_trace(p, baseline->fft[ch].bins_dbfs, IM_COL32(141, 151, 172, 220));
            spectrum_trace(p, frame->fft[ch].bins_dbfs, ch ? IM_COL32(105, 222, 166, 255) : trace1);
            for (unsigned lane = 0; lane < 2; ++lane) {
                const auto hz = expected_rx_offset(frame->rf.tx_lo_hz, frame->rf.rx_lo_hz, marker_tones.hz[lane]);
                const auto tint = lane ? warn : ImVec4(0.88f, 0.61f, 0.99f, 1.f);
                const auto v = peak_near(frame->fft[ch], hz, rate, 2);
                if (v) {
                    const float x = static_cast<float>(hz/rate + 0.5);
                    p.line(x, 0, x, 1, lane ? trace2 : marker);
                    const auto ref = baseline ? peak_near(baseline->fft[ch], hz, rate, 2) : std::nullopt;
                    if (ref) ImGui::TextColored(tint, "TX%u marker %+.1f kHz  |  peak %+.1f kHz, %.1f dBFS  |  ref %+.1f dB",
                                               lane+1, hz/1000., v->hz/1000., v->dbfs, v->dbfs-ref->dbfs);
                    else ImGui::TextColored(tint, "TX%u marker %+.1f kHz  |  peak %+.1f kHz, %.1f dBFS",
                                            lane+1, hz/1000., v->hz/1000., v->dbfs);
                } else ImGui::TextDisabled("TX%u marker outside RX span", lane+1);
            }
            ImGui::Spacing();
            ImGui::PopID();
        }
    }

    void diagnostics(const State& s)
    {
        ImGui::SeparatorText("Receive");
        ImGui::Text("Delivered / ch: %llu", ull(s.rx_count));
        ImGui::Text("Gap indicators: %llu   Receive waits: %llu", ull(s.rx_gaps), ull(s.rx_waits));
        if (s.rx_frame) ImGui::Text("FFT first tick: %llu   Hann FFT: %zu", ull(s.rx_frame->first_tick), fft_size);
        ImGui::SeparatorText("Transmit");
        ImGui::Text("Host accepted / ch: %llu   Send waits: %llu", ull(s.tx_count), ull(s.tx_waits));
        if (s.playback) {
            ImGui::Text("%s / ch: %llu", s.mock ? "Simulated settled playback" : "Verified FPGA playback", ull(s.played_count));
            ImGui::Text("Last settled segment: %llu samples / ch, %llu packets", ull(s.playback->samples_per_channel), ull(s.playback->packets));
            ImGui::Text("Segment ticks: %llu .. %llu", ull(s.playback->first_tick), ull(s.playback->last_tick));
        } else ImGui::TextDisabled("Playback report is only available after TX settles");
        ImGui::TextDisabled("Digital playback is not a measurement of RF output power.");
        ImGui::SeparatorText("Stream generations");
        ImGui::Text("RX %llu   TX %llu", ull(s.rx_generation), ull(s.tx_generation));
    }

    void measurements(const State& s)
    {
        if (!s.connected || (baseline && !comparable(baseline->rf, s.applied))) baseline.reset();
        if (!ImGui::BeginTabBar("Measurements")) return;
        if (ImGui::BeginTabItem("RX spectrum")) { spectrum_tab(s); ImGui::EndTabItem(); }
        if (ImGui::BeginTabItem("RX time domain")) {
            if (s.reconfiguring || !s.rx_frame) ImGui::TextDisabled("Waiting for RX samples");
            else for (unsigned ch = 0; ch < 2; ++ch) {
                ImGui::SeparatorText(ch ? "RX2 I/Q" : "RX1 I/Q");
                wave(s.rx_frame->iq[ch], s.rx_frame->rf.sample_rate_hz, 158);
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("TX baseband")) {
            if (s.reconfiguring || !s.tx_frame) ImGui::TextDisabled("Waiting for host TX submissions");
            else for (unsigned ch = 0; ch < 2; ++ch) {
                ImGui::SeparatorText(ch ? "TX2 host I/Q" : "TX1 host I/Q");
                ImGui::TextDisabled("%s", s.tx_frame->tones.enabled[ch] ? "Test tone" : "I/Q zero");
                wave(s.tx_frame->iq[ch], s.tx_frame->rf.sample_rate_hz, 158);
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Diagnostics")) { diagnostics(s); ImGui::EndTabItem(); }
        ImGui::EndTabBar();
    }
};

#ifndef _WIN32
struct Desktop {
    GLFWwindow* window = nullptr;
    bool glfw = false, context = false, platform = false, graphics = false;
    bool open(bool hidden)
    {
        glfwSetErrorCallback([](int, const char* why) { std::fprintf(stderr, "GLFW: %s\n", why); });
        if (!(glfw = glfwInit())) return false;
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 0);
        glfwWindowHint(GLFW_VISIBLE, hidden ? GLFW_FALSE : GLFW_TRUE);
        window = glfwCreateWindow(1320, 880, "U230 IQTAXI Diagnostic Console", nullptr, nullptr);
        if (!window) return false;
        glfwSetWindowSizeLimits(window, 960, 650, GLFW_DONT_CARE, GLFW_DONT_CARE);
        glfwMakeContextCurrent(window);
        glfwSwapInterval(hidden ? 0 : 1);
        return true;
    }
    bool bind()
    {
        if (!(platform = ImGui_ImplGlfw_InitForOpenGL(window, true))) return false;
        graphics = ImGui_ImplOpenGL3_Init("#version 130");
        return graphics;
    }
    bool poll() { glfwPollEvents(); return glfwWindowShouldClose(window); }
    void new_frame()
    {
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
    }
    bool render()
    {
        int width, height;
        glfwGetFramebufferSize(window, &width, &height);
        if (width && height) {
            glViewport(0, 0, width, height);
            glClearColor(0.06f, 0.09f, 0.13f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            glfwSwapBuffers(window);
        }
        return true;
    }
    void wait() { glfwWaitEventsTimeout(0.025); }
    ~Desktop()
    {
        if (graphics) ImGui_ImplOpenGL3_Shutdown();
        if (platform) ImGui_ImplGlfw_Shutdown();
        if (context) ImGui::DestroyContext();
        if (window) glfwDestroyWindow(window);
        if (glfw) glfwTerminate();
    }
};
#endif

bool init(Desktop& desktop, bool hidden)
{
        if (!desktop.open(hidden)) return false;
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        desktop.context = true;
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.Fonts->AddFontDefaultVector();
        ImGui::StyleColorsDark();
        auto& style = ImGui::GetStyle();
        style.FontSizeBase = 15;
        style.WindowPadding = {16, 12};
        style.ItemSpacing = {10, 7};
        style.FramePadding = {9, 5};
        style.FrameRounding = 5;
        style.ChildRounding = 8;
        style.TabRounding = 5;
        auto* color = style.Colors;
        color[ImGuiCol_WindowBg] = {0.044f, 0.059f, 0.096f, 1.f};
        color[ImGuiCol_ChildBg] = {0.065f, 0.086f, 0.135f, 1.f};
        color[ImGuiCol_Border] = {0.18f, 0.23f, 0.32f, 1.f};
        color[ImGuiCol_FrameBg] = {0.11f, 0.16f, 0.24f, 1.f};
        color[ImGuiCol_Button] = {0.14f, 0.31f, 0.48f, 1.f};
        color[ImGuiCol_Header] = {0.13f, 0.28f, 0.43f, 1.f};
        return desktop.bind();
}
} // namespace

int main(int argc, char** argv)
{
#ifdef _WIN32
    const ConsoleQuickEditGuard console_quick_edit;
#endif
    const bool smoke = argc == 2 && std::strcmp(argv[1], "--smoke-test") == 0;
    const bool rx_only = argc == 2 && std::strcmp(argv[1], "--hardware-rx-smoke") == 0;
    const bool restart_tx = argc == 2 && std::strcmp(argv[1], "--hardware-restart-61m") == 0;
    const bool full_rate = restart_tx || (argc == 2 && std::strcmp(argv[1], "--hardware-smoke-61m") == 0);
    const int rf_lane = argc == 2 && std::strcmp(argv[1], "--bench-tx1") == 0 ? 0 :
                        argc == 2 && std::strcmp(argv[1], "--bench-tx2") == 0 ? 1 : -1;
    const bool hardware = rx_only || full_rate || rf_lane >= 0 ||
                          (argc == 2 && std::strcmp(argv[1], "--hardware-smoke") == 0);
    const bool mock = smoke || (argc == 2 && std::strcmp(argv[1], "--mock") == 0);
    if (argc != 1 && !mock && !hardware) {
        std::fprintf(stderr, "Usage: %s [--mock | --smoke-test | --hardware-rx-smoke | --hardware-smoke | --hardware-smoke-61m | --hardware-restart-61m | --bench-tx1 | --bench-tx2]\n",
                     argv[0]);
        return 2;
    }
    Desktop desktop;
    if (!init(desktop, smoke)) { std::fprintf(stderr, "Cannot initialize the U230 desktop renderer\n"); return 1; }
    Session session(mock);
    Panel panel;
    bool closing = false;
    bool verified = false, rf_detected = false;
    float quiet_peak = display_floor_dbfs;
    float on_delta = 0, on_snr = 0;
    const auto deadline = Clock::now() + std::chrono::seconds(hardware ? 180 : 7);
    int smoke_phase = 0;
    unsigned completed_tx_runs = 0;
    while (true) {
        closing |= desktop.poll();
        const auto s = session.state();
        if (closing && !s.busy) {
            if (!s.connected) {
                if (!s.error.empty()) std::fprintf(stderr, "U230 shutdown: %s\n", s.error.c_str());
                if (!s.error.empty() || ((smoke || hardware) && !verified)) return 1;
                return rf_lane >= 0 && !rf_detected ? 3 : 0;
            }
            session.submit(Action::disconnect);
        }
        if (smoke || hardware) {
            if (Clock::now() >= deadline || !s.error.empty()) {
                std::fprintf(stderr, "U230 window smoke failed at phase %d: %s\n", smoke_phase, s.error.c_str());
                return 1;
            }
            if (smoke_phase == 0) {
                auto rf = default_rf();
                if (hardware) rf.rx_lo_hz = rf.tx_lo_hz = 1850000000;
                if (full_rate || rf_lane >= 0) {
                    rf.sample_rate_hz = 61440000;
                    rf.rx_bandwidth_hz = rf.tx_bandwidth_hz = 56000000;
                }
                if (rf_lane >= 0) rf.tx_attenuation_mdB[1 - rf_lane] = 89750;
                if (session.submit(Action::connect, rf)) ++smoke_phase;
            }
            else if (smoke_phase == 1 && s.connected && session.submit(Action::start_rx)) ++smoke_phase;
            else if (smoke_phase == 2 && rx_only) {
                if (s.rx_frame && s.rx_count >= s.applied.sample_rate_hz && session.submit(Action::stop_rx))
                    ++smoke_phase;
            }
            else if (smoke_phase == 3 && rx_only) {
                if (!s.rx && !s.busy) {
                    verified = s.rf_known && !s.applied.tx_enabled && s.rx_count > 0 && s.rx_gaps == 0;
                    std::printf("%s U230 hardware GUI RX only rate=%u RX=%llu gaps=%llu muted=%d\n",
                                verified ? "PASS" : "FAIL", s.applied.sample_rate_hz,
                                ull(s.rx_count), ull(s.rx_gaps), s.rf_known && !s.applied.tx_enabled);
                    closing = true;
                    ++smoke_phase;
                }
            }
            else if (smoke_phase == 2 && s.rx_frame && rf_lane >= 0) {
                const auto peak = peak_near(s.rx_frame->fft[rf_lane], 960000, s.applied.sample_rate_hz, 1);
                if (!peak) return 1;
                quiet_peak = peak->dbfs;
                ToneSettings tone;
                tone.enabled = {rf_lane == 0, rf_lane == 1};
                tone.hz = {960000, 960000};
                tone.amplitude = {2048.f / 32767.f, 2048.f / 32767.f};
                if (session.set_tones(tone) && session.submit(Action::start_tx)) ++smoke_phase;
            }
            else if (smoke_phase == 2 && s.rx_frame &&
                     session.submit(hardware ? Action::start_tx_muted : Action::start_tx)) ++smoke_phase;
            else if (smoke_phase == 3 && s.rx_frame && s.tx_frame && rf_lane >= 0) {
                if (s.tx_count >= s.applied.sample_rate_hz / 4) {
                    const auto& fft = s.rx_frame->fft[rf_lane];
                    if (const auto peak = peak_near(fft, 960000, s.applied.sample_rate_hz, 1)) {
                        const auto delta = peak->dbfs - quiet_peak;
                        if (delta > on_delta) {
                            on_delta = delta;
                            on_snr = peak->dbfs - fft.noise_dbfs;
                        }
                    }
                }
                if (s.tx_count >= s.applied.sample_rate_hz && session.submit(Action::stop_tx)) ++smoke_phase;
            }
            else if (smoke_phase == 3 && s.rx_frame && s.tx_frame &&
                     (!hardware || s.tx_count >= (restart_tx ? uint64_t(s.applied.sample_rate_hz) * 3 :
                                                  s.applied.sample_rate_hz / 2)) &&
                     session.submit(Action::stop_tx)) ++smoke_phase;
            else if (smoke_phase == 4 && s.playback && !s.tx && !s.busy) {
                verified = s.rf_known && !s.applied.tx_enabled && s.played_count == s.tx_count &&
                           s.tx_count > 0 && s.rx_count > 0 && s.rx_gaps == 0;
                if (hardware) {
                    std::printf("%s U230 hardware GUI rate=%u RX=%llu TX=%llu played=%llu gaps=%llu muted=%d\n",
                                verified ? "PASS" : "FAIL",
                                s.applied.sample_rate_hz, ull(s.rx_count), ull(s.tx_count),
                                ull(s.played_count), ull(s.rx_gaps), s.rf_known && !s.applied.tx_enabled);
                    if (rf_lane >= 0) {
                        rf_detected = on_delta >= 10 && on_snr >= 15;
                        std::printf("%s U230 RF TX%d to RX%d at +960 kHz on/off=%.2f dB above_noise=%.2f dB\n",
                                    rf_detected ? "PASS" : "FAIL", rf_lane + 1, rf_lane + 1, on_delta, on_snr);
                    }
                } else
                    std::printf("PASS U230 GUI mock frame, RX FFT, TX preview, settled playback\n");
                if (restart_tx && verified && ++completed_tx_runs == 1) {
                    smoke_phase = 2;
                } else {
                    closing = true;
                    ++smoke_phase;
                }
            }
        }
        desktop.new_frame();
        ImGui::NewFrame();
        const auto* viewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(viewport->WorkPos);
        ImGui::SetNextWindowSize(viewport->WorkSize);
        ImGui::Begin("U230", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar);
        ImGui::BeginDisabled(closing || smoke || hardware);
        panel.toolbar(session, s);
        ImGui::BeginChild("Controls", ImVec2(338, 0), ImGuiChildFlags_Borders);
        panel.controls(session, s);
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("Measurements", ImVec2(0, 0), ImGuiChildFlags_Borders);
        panel.measurements(s);
        ImGui::EndChild();
        ImGui::EndDisabled();
        ImGui::End();
        ImGui::Render();
        if (!desktop.render()) return 1;
        // 30 Hz is enough for diagnostic plots; never poll/render at DMA rate.
        desktop.wait();
    }
}
