#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cwchar>

namespace {

bool g_clean_close = false;

LRESULT CALLBACK dirty_wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_CLOSE) {
        if (g_clean_close) {
            ::DestroyWindow(hwnd);
            return 0;
        }
        // Simulate unsaved-work dialog blocking automatic window closure.
        return 0;
    }
    if (msg == WM_DESTROY) {
        ::PostQuitMessage(0);
        return 0;
    }
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmd_line, int) {
    g_clean_close = (cmd_line != nullptr && std::wcsstr(cmd_line, L"--clean-close") != nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = dirty_wnd_proc;
    wc.hInstance = instance;
    wc.lpszClassName = L"JarvisDirtyWindowHelperClass";
    ::RegisterClassW(&wc);

    HWND hwnd = ::CreateWindowExW(
        0,
        wc.lpszClassName,
        L"Unsaved Document - Helper",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        320,
        240,
        nullptr,
        nullptr,
        instance,
        nullptr);
    if (hwnd == nullptr) {
        return 1;
    }

    ::ShowWindow(hwnd, SW_SHOW);
    ::UpdateWindow(hwnd);

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
    return 0;
}
