#include "u230_extio_panel.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cmath>
#include <cwchar>
#include <stdexcept>

namespace u230_extio {
namespace {
HWND panel;

void set_status(HWND window, const wchar_t* message)
{
    SetDlgItemTextW(window, IDC_U230_STATUS, message);
}

void set_mhz(HWND window, int id, double hz)
{
    wchar_t text[32];
    std::swprintf(text, 32, L"%.6f", hz / 1e6);
    SetDlgItemTextW(window, id, text);
}

void refresh(HWND window, const wchar_t* message)
{
    RxSettings settings{};
    bool connected;
    try { connected = read_settings(settings); }
    catch (const std::exception& error) {
        EnableWindow(GetDlgItem(window, IDOK), FALSE);
        SetDlgItemTextA(window, IDC_U230_STATUS, error.what());
        return;
    }
    set_mhz(window, IDC_U230_LO, static_cast<double>(settings.lo_hz));
    set_mhz(window, IDC_U230_BANDWIDTH, settings.bandwidth_hz);
    SetDlgItemInt(window, IDC_U230_GAIN, settings.gain_db, TRUE);
    SendDlgItemMessageW(window, IDC_U230_RATE, CB_SETCURSEL, settings.rate_index, 0);
    EnableWindow(GetDlgItem(window, IDOK), connected);
    set_status(window, connected ? message : L"Start U230 in HDSDR to enable device control.");
}

double number(HWND window, int id, double minimum, double maximum, const char* error)
{
    wchar_t text[48];
    const auto length = GetDlgItemTextW(window, id, text, 48);
    wchar_t* end;
    const auto value = std::wcstod(text, &end);
    if (!length || length == 47 || end == text || *end || !std::isfinite(value) ||
        value < minimum || value > maximum)
        throw std::invalid_argument(error);
    return value;
}

void apply(HWND window)
{
    const auto selected = SendDlgItemMessageW(window, IDC_U230_RATE, CB_GETCURSEL, 0, 0);
    const double rate = selected == CB_ERR ? 0 : sample_rate(static_cast<int>(selected));
    if (!rate) throw std::invalid_argument("Select a sample rate.");
    const auto lo = number(window, IDC_U230_LO, 70, 2147.483646, "RX LO must be 70 to 2147.483646 MHz.");
    const auto gain = number(window, IDC_U230_GAIN, 0, 62, "RX gain must be 0 to 62 dB.");
    if (gain != std::trunc(gain)) throw std::invalid_argument("RX gain uses whole dB steps.");
    const auto bw = number(window, IDC_U230_BANDWIDTH, 0.2, rate / 1e6,
                           "RX bandwidth must be 0.2 MHz to the selected sample rate.");
    set_status(window, L"Applying U230 settings...");
    UpdateWindow(GetDlgItem(window, IDC_U230_STATUS));
    apply_settings({uint64_t(std::llround(lo * 500000)) * 2, static_cast<int>(gain),
                    static_cast<int>(selected), uint32_t(std::llround(bw * 1e6))});
    refresh(window, L"Applied to U230.");
}

INT_PTR CALLBACK dialog(HWND window, UINT message, WPARAM command, LPARAM)
{
    switch (message) {
    case WM_INITDIALOG:
        for (int index = 0; const double rate = sample_rate(index); ++index) {
            wchar_t text[32];
            std::swprintf(text, 32, L"%.2f", rate / 1e6);
            SendDlgItemMessageW(window, IDC_U230_RATE, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
        }
        return TRUE;
    case WM_COMMAND:
        switch (LOWORD(command)) {
        case IDOK:
            try { apply(window); }
            catch (const std::exception& error) { SetDlgItemTextA(window, IDC_U230_STATUS, error.what()); }
            return TRUE;
        case IDCANCEL:
            DestroyWindow(window);
            return TRUE;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(window);
        return TRUE;
    case WM_NCDESTROY:
        panel = nullptr;
        break;
    }
    return FALSE;
}
}

void show_panel()
{
    if (!panel) {
        HMODULE module;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                reinterpret_cast<LPCWSTR>(&panel), &module)) return;
        panel = CreateDialogParamW(module, MAKEINTRESOURCEW(IDD_U230_RX_PANEL), GetActiveWindow(), dialog, 0);
        if (!panel) return;
    }
    refresh(panel, L"Apply to update the receiver.");
    ShowWindow(panel, SW_SHOWNORMAL);
    SetActiveWindow(panel);
}

void hide_panel()
{
    if (panel) DestroyWindow(panel);
}
}
