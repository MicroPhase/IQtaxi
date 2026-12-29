#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

class ConsoleQuickEditGuard {
public:
    ConsoleQuickEditGuard()
    {
        input_ = GetStdHandle(STD_INPUT_HANDLE);
        if (!GetConsoleMode(input_, &original_) || !(original_ & ENABLE_QUICK_EDIT_MODE)) return;
        // Console text selection can block log writes on the RF control thread.
        applied_ = (original_ | ENABLE_EXTENDED_FLAGS) & ~ENABLE_QUICK_EDIT_MODE;
        changed_ = SetConsoleMode(input_, applied_) != FALSE;
    }

    ~ConsoleQuickEditGuard()
    {
        DWORD current;
        if (changed_ && GetConsoleMode(input_, &current) && current == applied_)
            SetConsoleMode(input_, original_ | ENABLE_EXTENDED_FLAGS);
    }

    ConsoleQuickEditGuard(const ConsoleQuickEditGuard&) = delete;
    ConsoleQuickEditGuard& operator=(const ConsoleQuickEditGuard&) = delete;

private:
    HANDLE input_ = nullptr;
    DWORD original_ = 0, applied_ = 0;
    bool changed_ = false;
};

struct Desktop {
    HWND window = nullptr;
    bool closing = false;
    bool platform = false, graphics = false, context = false;
    Microsoft::WRL::ComPtr<ID3D11Device> device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> immediate;
    Microsoft::WRL::ComPtr<IDXGISwapChain> swap;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> target;
    UINT width = 0, height = 0;
    HINSTANCE instance = GetModuleHandleW(nullptr);

    static LRESULT CALLBACK dispatch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<Desktop*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (self && msg == WM_CLOSE) {
            self->closing = true;
            return 0;
        }
        if (msg == WM_GETMINMAXINFO) {
            reinterpret_cast<MINMAXINFO*>(lp)->ptMinTrackSize = {960, 650};
            return 0;
        }
        if (self && self->platform && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    bool open(bool hidden)
    {
        WNDCLASSW cls{};
        cls.lpfnWndProc = dispatch;
        cls.hInstance = instance;
        cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        cls.lpszClassName = L"IQTaxiU230DiagnosticConsole";
        if (!RegisterClassW(&cls)) return false;
        window = CreateWindowExW(0, cls.lpszClassName, L"U230 IQTAXI Diagnostic Console",
                                 WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                 1320, 880, nullptr, nullptr, instance, this);
        if (!window) return false;
        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferCount = 2;
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.OutputWindow = window;
        desc.SampleDesc.Count = 1;
        desc.Windowed = TRUE;
        auto create = [&](D3D_DRIVER_TYPE type) {
            return D3D11CreateDeviceAndSwapChain(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                &desc, swap.ReleaseAndGetAddressOf(), device.ReleaseAndGetAddressOf(), nullptr,
                immediate.ReleaseAndGetAddressOf());
        };
        if (FAILED(create(D3D_DRIVER_TYPE_HARDWARE)) && FAILED(create(D3D_DRIVER_TYPE_WARP))) return false;
        if (!hidden) ShowWindow(window, SW_SHOW);
        return true;
    }

    bool bind()
    {
        platform = ImGui_ImplWin32_Init(window);
        graphics = platform && ImGui_ImplDX11_Init(device.Get(), immediate.Get());
        return graphics;
    }

    bool poll()
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return closing;
    }
    void new_frame()
    {
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
    }
    bool render()
    {
        RECT rect;
        if (!GetClientRect(window, &rect)) return false;
        const auto w = static_cast<UINT>(rect.right), h = static_cast<UINT>(rect.bottom);
        if (IsIconic(window) || !w || !h) return true;
        if (w != width || h != height) {
            immediate->OMSetRenderTargets(0, nullptr, nullptr);
            target.Reset();
            Microsoft::WRL::ComPtr<ID3D11Texture2D> buffer;
            if (FAILED(swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0)) ||
                FAILED(swap->GetBuffer(0, IID_PPV_ARGS(buffer.GetAddressOf()))) ||
                FAILED(device->CreateRenderTargetView(buffer.Get(), nullptr, target.GetAddressOf())))
                return false;
            width = w;
            height = h;
        }
        const float clear[]{0.06f, 0.09f, 0.13f, 1.0f};
        auto* view = target.Get();
        immediate->OMSetRenderTargets(1, &view, nullptr);
        immediate->ClearRenderTargetView(view, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        return SUCCEEDED(swap->Present(1, 0));
    }
    void wait() { MsgWaitForMultipleObjects(0, nullptr, FALSE, 25, QS_ALLINPUT); }

    ~Desktop()
    {
        if (graphics) ImGui_ImplDX11_Shutdown();
        if (platform) ImGui_ImplWin32_Shutdown();
        if (context) ImGui::DestroyContext();
        if (window) DestroyWindow(window);
        UnregisterClassW(L"IQTaxiU230DiagnosticConsole", instance);
    }
};
