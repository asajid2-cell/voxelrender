#include "StartupProgress.h"

#include <cmath>
#include <cstdio>
#include <string>

namespace VENPOD {

namespace {

constexpr int kWindowWidth = 640;
constexpr int kWindowHeight = 150;
constexpr wchar_t kWindowClass[] = L"VENPODStartupProgressWindow";

std::wstring Widen(const std::string& value) {
    if (value.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(
        CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, value.c_str(), static_cast<int>(value.size()), wide.data(), length);
    return wide;
}

} // namespace

StartupProgress::~StartupProgress() {
    Close();
}

void StartupProgress::RegisterClassOnce() {
    static bool registered = false;
    if (registered) {
        return;
    }
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &StartupProgress::WindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);
    registered = true;
}

void StartupProgress::Show(const std::string& title) {
    if (m_hwnd) {
        return;
    }
    m_title = title.empty() ? "VENPOD" : title;
    RegisterClassOnce();

    const int screenWidth = GetSystemMetrics(SM_CXSCREEN);
    const int screenHeight = GetSystemMetrics(SM_CYSCREEN);
    const int x = (screenWidth - kWindowWidth) / 2;
    const int y = (screenHeight - kWindowHeight) / 2;

    m_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kWindowClass,
        L"VENPOD",
        WS_POPUP,
        x,
        y,
        kWindowWidth,
        kWindowHeight,
        nullptr,
        nullptr,
        GetModuleHandleW(nullptr),
        this);
    if (!m_hwnd) {
        return;
    }
    ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(m_hwnd);
}

void StartupProgress::SetStatus(const std::string& status, float fraction) {
    m_status = status;
    m_fraction = fraction;
    m_compiling = false;
    if (m_hwnd) {
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void StartupProgress::SetCompilingShader(
    const std::string& file,
    const std::string& target,
    const std::string& entry) {
    m_compileFile = file;
    m_compileTarget = target;
    m_compileEntry = entry;
    m_compiling = true;
    m_fraction = -1.0f;
    m_compileStartMs = GetTickCount64();
    if (m_hwnd) {
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }
}

void StartupProgress::Pump() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (m_hwnd) {
        InvalidateRect(m_hwnd, nullptr, FALSE);
        UpdateWindow(m_hwnd);
    }
}

void StartupProgress::ShowError(const std::string& message) const {
    const std::wstring text = Widen(message);
    MessageBoxW(
        m_hwnd,
        text.c_str(),
        L"VENPOD startup failed",
        MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

void StartupProgress::Close() {
    if (m_hwnd) {
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
}

void StartupProgress::Paint(HDC hdc) {
    RECT rc;
    GetClientRect(m_hwnd, &rc);
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    if (width <= 0 || height <= 0) {
        return;
    }

    // Draw into an off-screen bitmap so the animated bar does not flicker.
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP backBuffer = CreateCompatibleBitmap(hdc, width, height);
    HGDIOBJ oldBitmap = SelectObject(mem, backBuffer);

    HBRUSH background = CreateSolidBrush(RGB(18, 20, 24));
    FillRect(mem, &rc, background);
    DeleteObject(background);

    HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HGDIOBJ oldFont = SelectObject(mem, font);
    SetBkMode(mem, TRANSPARENT);

    SetTextColor(mem, RGB(240, 243, 249));
    const std::wstring title = Widen(m_title);
    RECT titleRc{24, 16, width - 24, 42};
    DrawTextW(
        mem, title.c_str(), -1, &titleRc,
        DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    std::string statusText = m_status;
    if (m_compiling) {
        const unsigned long long now = GetTickCount64();
        const double elapsed =
            now >= m_compileStartMs
                ? static_cast<double>(now - m_compileStartMs) / 1000.0
                : 0.0;
        char line[512];
        if (m_compileTarget.empty() && m_compileEntry.empty()) {
            std::snprintf(
                line, sizeof(line),
                "Compiling shader %s  (%.1f s)",
                m_compileFile.c_str(), elapsed);
        } else {
            std::snprintf(
                line, sizeof(line),
                "Compiling shader %s  [%s %s]  (%.1f s)",
                m_compileFile.c_str(),
                m_compileTarget.c_str(),
                m_compileEntry.c_str(),
                elapsed);
        }
        statusText = line;
    }
    SetTextColor(mem, RGB(196, 205, 220));
    const std::wstring status = Widen(statusText);
    RECT statusRc{24, 46, width - 24, 70};
    DrawTextW(
        mem, status.c_str(), -1, &statusRc,
        DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);

    const int barLeft = 24;
    const int barRight = width - 24;
    const int barTop = 96;
    const int barBottom = 120;
    RECT barRc{barLeft, barTop, barRight, barBottom};
    HBRUSH barBackground = CreateSolidBrush(RGB(46, 52, 62));
    FillRect(mem, &barRc, barBackground);
    DeleteObject(barBackground);

    RECT fillRc = barRc;
    if (m_fraction >= 0.0f) {
        const float clamped =
            m_fraction < 0.0f ? 0.0f : (m_fraction > 1.0f ? 1.0f : m_fraction);
        fillRc.right = barLeft +
            static_cast<int>((barRight - barLeft) * clamped);
    } else {
        const int totalWidth = barRight - barLeft;
        const int segmentWidth = totalWidth / 4;
        const double phase =
            std::fmod(static_cast<double>(GetTickCount64()) / 1400.0, 1.0);
        const int fillLeft =
            barLeft + static_cast<int>((totalWidth - segmentWidth) * phase);
        fillRc.left = fillLeft;
        fillRc.right = fillLeft + segmentWidth;
    }
    if (fillRc.right > fillRc.left) {
        HBRUSH fill = CreateSolidBrush(RGB(94, 168, 255));
        FillRect(mem, &fillRc, fill);
        DeleteObject(fill);
    }

    BitBlt(hdc, 0, 0, width, height, mem, 0, 0, SRCCOPY);

    SelectObject(mem, oldFont);
    SelectObject(mem, oldBitmap);
    DeleteObject(backBuffer);
    DeleteDC(mem);
}

LRESULT CALLBACK StartupProgress::WindowProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    StartupProgress* self = reinterpret_cast<StartupProgress*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(
                hwnd, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(create->lpCreateParams));
            return TRUE;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            if (self) {
                self->Paint(hdc);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace VENPOD
