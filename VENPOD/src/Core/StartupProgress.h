#pragma once

// Startup progress window: a small always-on-top Win32 window that says what the
// engine is doing while it initializes (including slow runtime shader compiles).
// Pure GDI so it can be shown before the DX12 device, swap chain or renderer exist.

#include <string>

#ifdef _WIN32
#include <Windows.h>
#endif

namespace VENPOD {

class StartupProgress {
public:
    StartupProgress() = default;
    ~StartupProgress();

    StartupProgress(const StartupProgress&) = delete;
    StartupProgress& operator=(const StartupProgress&) = delete;

    // Creates and shows the window. Safe to call more than once.
    void Show(const std::string& title = "VENPOD");
    // Replaces the status line. fraction in [0,1] renders a determinate bar;
    // a negative fraction renders an animated indeterminate bar.
    void SetStatus(const std::string& status, float fraction = -1.0f);
    // Shows the shader currently being compiled with a live elapsed clock.
    void SetCompilingShader(
        const std::string& file,
        const std::string& target,
        const std::string& entry);
    // Processes pending window messages so the window stays responsive and repaints.
    void Pump();
    // Shows a modal error dialog; used when initialization fails before the main loop.
    void ShowError(const std::string& message) const;
    // Destroys the window.
    void Close();
    bool IsOpen() const { return m_hwnd != nullptr; }

private:
#ifdef _WIN32
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void Paint(HDC hdc);
    void RegisterClassOnce();
    HWND m_hwnd = nullptr;
#else
    void* m_hwnd = nullptr;
#endif

    std::string m_title;
    std::string m_status;
    std::string m_compileFile;
    std::string m_compileTarget;
    std::string m_compileEntry;
    float m_fraction = -1.0f;
    bool m_compiling = false;
    unsigned long long m_compileStartMs = 0;
};

} // namespace VENPOD
