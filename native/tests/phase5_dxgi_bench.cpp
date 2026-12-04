#include "jarvis/app_controller.hpp"
#include "jarvis/audio/spsc_ring_buffer.hpp"
#include "jarvis/ipc/named_pipe_server.hpp"
#include "jarvis/ipc/worker_supervisor.hpp"
#include "jarvis/vision/dxgi_capture.hpp"
#include "jarvis/vision/privacy_filter.hpp"
#include "jarvis/vision/winrt_ocr.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

namespace {

std::filesystem::path find_repo_file(const std::filesystem::path& rel) {
    for (const auto& prefix : {
             std::filesystem::path("."),
             std::filesystem::path(".."),
             std::filesystem::path("..") / "..",
         }) {
        const auto p = prefix / rel;
        if (std::filesystem::exists(p)) {
            return p;
        }
    }
    return {};
}

std::vector<DWORD> find_child_pids(DWORD parent_pid) {
    std::vector<DWORD> children;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return children;
    }
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (::Process32FirstW(snap, &entry)) {
        do {
            if (entry.th32ParentProcessID == parent_pid) {
                children.push_back(entry.th32ProcessID);
            }
        } while (::Process32NextW(snap, &entry));
    }
    ::CloseHandle(snap);
    return children;
}

}  // namespace

TEST_CASE("Phase 5: PrivacyFilter blocks blacklisted executables and window titles",
          "[phase5][vision][privacy]") {
    jarvis::vision::PrivacyFilter filter;
    const std::filesystem::path blocklist =
        find_repo_file(std::filesystem::path("config") / "privacy_blocklist.json");
    REQUIRE_FALSE(blocklist.empty());
    REQUIRE(filter.load_blocklist(blocklist));

    REQUIRE(filter.is_blocked("C:\\Program Files\\1Password\\1password.exe", "Vault"));
    REQUIRE(filter.is_blocked("bitwarden.exe", "Bitwarden"));
    REQUIRE(filter.is_blocked("msedge.exe", "Online Banking - InPrivate"));
    REQUIRE(filter.is_blocked("chrome.exe", "Sign In - Incognito"));
    REQUIRE_FALSE(filter.is_blocked("notepad.exe", "notes.txt - Notepad"));
}

TEST_CASE("Phase 5: Single-shot DXGI capture completes under 15 ms and releases handles",
          "[phase5][vision][dxgi]") {
    jarvis::vision::PrivacyFilter filter;
    jarvis::vision::DxgiCapture capture;
    REQUIRE_FALSE(capture.has_device());
    REQUIRE(capture.warmup_device());
    REQUIRE(capture.has_device());

    const HDESK desktop_before = ::GetThreadDesktop(::GetCurrentThreadId());

    const auto cold_t0 = std::chrono::steady_clock::now();
    const auto cold_frame = capture.capture_frame(&filter);
    const auto cold_t1 = std::chrono::steady_clock::now();
    const double cold_capture_ms =
        std::chrono::duration<double, std::milli>(cold_t1 - cold_t0).count();

    REQUIRE(cold_frame.ok);
    REQUIRE(capture.has_device());
    REQUIRE(::GetThreadDesktop(::GetCurrentThreadId()) == desktop_before);

    const auto t0 = std::chrono::steady_clock::now();
    const auto frame = capture.capture_frame(&filter);
    const auto t1 = std::chrono::steady_clock::now();
    const double warm_capture_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();

    std::cout << "[Phase5 DXGI] ok=" << frame.ok
              << " blocked=" << frame.blocked_by_privacy
              << " cold_ms=" << cold_capture_ms
              << " capture_ms=" << warm_capture_ms
              << " error=" << frame.error << '\n';

    REQUIRE(frame.ok);
    REQUIRE(frame.width > 0);
    REQUIRE(frame.height > 0);
    REQUIRE_FALSE(frame.bgra_pixels.empty());
    REQUIRE(cold_capture_ms < 15.0);
    REQUIRE(warm_capture_ms < 15.0);
    REQUIRE(::GetThreadDesktop(::GetCurrentThreadId()) == desktop_before);

    capture.release_device();
    REQUIRE_FALSE(capture.has_device());
}

TEST_CASE("Phase 5: WorkerSupervisor restarts killed jarvis_brain and restores IPC under 2 seconds",
          "[phase5][hardening][supervisor]") {
    jarvis::audio::SpscRingBuffer<std::int16_t> playback_ring(4096);
    std::atomic<std::uint64_t> active_epoch{1};

    std::mutex ready_mu;
    std::condition_variable ready_cv;
    std::uint64_t worker_ready_count = 0;

    jarvis::ipc::NamedPipeServer server(
        active_epoch,
        playback_ring,
        [&](std::string_view json_utf8) {
            const auto doc = nlohmann::json::parse(json_utf8, nullptr, false);
            if (!doc.is_discarded() && doc.value("type", std::string{}) == "worker_ready") {
                {
                    std::lock_guard<std::mutex> lock(ready_mu);
                    ++worker_ready_count;
                }
                ready_cv.notify_all();
            }
        });
    REQUIRE(server.start());

    const std::filesystem::path brain_dir = find_repo_file("brain");
    REQUIRE_FALSE(brain_dir.empty());

    std::filesystem::path python_exe = L"python.exe";
    const auto venv_py = brain_dir / ".venv" / "Scripts" / "python.exe";
    if (std::filesystem::exists(venv_py)) {
        python_exe = venv_py;
    }

    jarvis::ipc::WorkerLaunchConfig cfg{};
    cfg.python_executable = python_exe;
    cfg.working_directory = brain_dir;
    cfg.module_name = L"jarvis_brain.main --echo-test";
    cfg.initial_backoff_ms = 100;

    jarvis::ipc::WorkerSupervisor supervisor(cfg);
    REQUIRE(supervisor.launch());

    const auto init_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    {
        std::unique_lock<std::mutex> lock(ready_mu);
        const bool ready = ready_cv.wait_until(
            lock, init_deadline, [&]() { return worker_ready_count >= 1; });
        REQUIRE(ready);
    }
    while (!(server.is_ctrl_connected() && server.is_audio_connected()) &&
           std::chrono::steady_clock::now() < init_deadline) {
        std::this_thread::yield();
    }
    REQUIRE(server.is_ctrl_connected());
    REQUIRE(server.is_audio_connected());

    const auto children = find_child_pids(::GetCurrentProcessId());
    REQUIRE_FALSE(children.empty());

    std::uint64_t ready_before = 0;
    {
        std::lock_guard<std::mutex> lock(ready_mu);
        ready_before = worker_ready_count;
    }

    const auto kill_t0 = std::chrono::steady_clock::now();
    for (DWORD pid : children) {
        HANDLE h = ::OpenProcess(PROCESS_TERMINATE, FALSE, pid);
        if (h != nullptr) {
            (void)::TerminateProcess(h, 9);
            ::CloseHandle(h);
        }
    }

    const auto recover_deadline = kill_t0 + std::chrono::seconds(2);
    bool handshake_recovered = false;
    {
        std::unique_lock<std::mutex> lock(ready_mu);
        handshake_recovered = ready_cv.wait_until(
            lock,
            recover_deadline,
            [&]() { return worker_ready_count > ready_before; });
    }
    while (!(supervisor.restart_count() >= 1 &&
             server.is_ctrl_connected() &&
             server.is_audio_connected()) &&
           std::chrono::steady_clock::now() < recover_deadline) {
        std::this_thread::yield();
    }
    const auto kill_t1 = std::chrono::steady_clock::now();
    const double recover_ms =
        std::chrono::duration<double, std::milli>(kill_t1 - kill_t0).count();

    const auto new_children = find_child_pids(::GetCurrentProcessId());
    std::cout << "[Phase5 Supervisor] restart_count=" << supervisor.restart_count()
              << " worker_ready_count=" << worker_ready_count
              << " recover_ms=" << recover_ms << '\n';

    REQUIRE(handshake_recovered);
    REQUIRE(supervisor.restart_count() >= 1);
    REQUIRE(server.is_ctrl_connected());
    REQUIRE(server.is_audio_connected());
    REQUIRE_FALSE(new_children.empty());
    REQUIRE(new_children != children);
    REQUIRE(recover_ms < 2000.0);

    supervisor.shutdown();
    server.stop();
}

TEST_CASE("Phase 5: WinrtOcr initializes lazily on demand in recognize_bgra",
          "[phase5][vision][ocr]") {
    jarvis::vision::WinrtOcr ocr;
    REQUIRE_FALSE(ocr.is_initialized());

    std::vector<std::uint8_t> small_buf(4, 0U);
    const auto invalid = ocr.recognize_bgra(small_buf, 16, 16);
    REQUIRE_FALSE(invalid.ok);
    REQUIRE(invalid.error == "Invalid image buffer dimensions");
    REQUIRE_FALSE(ocr.is_initialized());

    std::vector<std::uint8_t> pixels(16U * 16U * 4U, 0U);
    const auto res = ocr.recognize_bgra(pixels, 16, 16);
    REQUIRE(res.error != "WinrtOcr not initialized");
    if (res.error != "WinRT C++/WinRT headers not available in current SDK" &&
        res.error != "WinrtOcr initialization failed") {
        REQUIRE(res.ok);
        REQUIRE(ocr.is_initialized());
    }
}

TEST_CASE("Phase 5: WinrtOcr works across STA init and fresh worker threads concurrently",
          "[phase5][vision][ocr]") {
    jarvis::vision::WinrtOcr ocr;
    std::vector<std::uint8_t> pixels(16U * 16U * 4U, 0U);

    bool init_ok = false;
    jarvis::vision::OcrResult sta_res{};
    std::thread sta_thread([&]() {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        init_ok = ocr.initialize();
        if (init_ok) {
            sta_res = ocr.recognize_bgra(pixels, 16, 16);
        }
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    });
    sta_thread.join();

    if (!init_ok) {
        SUCCEED("WinRT OCR unavailable on host");
        return;
    }

    REQUIRE(sta_res.ok);

    jarvis::vision::OcrResult r1{};
    jarvis::vision::OcrResult r2{};
    std::thread w1([&]() { r1 = ocr.recognize_bgra(pixels, 16, 16); });
    std::thread w2([&]() { r2 = ocr.recognize_bgra(pixels, 16, 16); });
    w1.join();
    w2.join();

    REQUIRE(r1.ok);
    REQUIRE(r2.ok);
}

namespace {

struct ScopedTestWindow {
    HWND hwnd{nullptr};
    std::wstring class_name;
    HINSTANCE hinst{nullptr};

    ScopedTestWindow(const wchar_t* cls, const wchar_t* title, int x, int y, bool focus)
        : class_name(cls), hinst(::GetModuleHandleW(nullptr)) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = ::DefWindowProcW;
        wc.hInstance = hinst;
        wc.lpszClassName = class_name.c_str();
        ::RegisterClassW(&wc);

        hwnd = ::CreateWindowExW(
            0,
            class_name.c_str(),
            title,
            WS_OVERLAPPEDWINDOW,
            x,
            y,
            320,
            240,
            nullptr,
            nullptr,
            hinst,
            nullptr);
        if (hwnd != nullptr) {
            ::ShowWindow(hwnd, focus ? SW_SHOW : SW_SHOWNOACTIVATE);
            if (focus) {
                ::SetForegroundWindow(hwnd);
            }
        }
    }

    ~ScopedTestWindow() {
        if (hwnd != nullptr) {
            ::DestroyWindow(hwnd);
        }
        ::UnregisterClassW(class_name.c_str(), hinst);
    }

    ScopedTestWindow(const ScopedTestWindow&) = delete;
    ScopedTestWindow& operator=(const ScopedTestWindow&) = delete;
};

void pump_win32_messages() {
    MSG msg{};
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }
}

}  // namespace

TEST_CASE("Phase 5: PrivacyFilter::check_visible_windows blocks visible background window while another window is focused",
          "[phase5][vision][privacy][multiwindow]") {
    jarvis::vision::PrivacyFilter filter;
    const std::filesystem::path blocklist =
        find_repo_file(std::filesystem::path("config") / "privacy_blocklist.json");
    REQUIRE_FALSE(blocklist.empty());
    REQUIRE(filter.load_blocklist(blocklist));

    ScopedTestWindow bg_win(
        L"JarvisTestBgPrivacyCls", L"1Password - Vault", 40, 40, false);
    ScopedTestWindow fg_win(
        L"JarvisTestFgPrivacyCls", L"notes.txt - Notepad", 420, 40, true);
    REQUIRE(bg_win.hwnd != nullptr);
    REQUIRE(fg_win.hwnd != nullptr);
    pump_win32_messages();

    REQUIRE(::IsWindowVisible(bg_win.hwnd) != FALSE);
    REQUIRE(::IsIconic(bg_win.hwnd) == FALSE);
    REQUIRE(::GetForegroundWindow() != bg_win.hwnd);

    const auto res = filter.check_visible_windows();
    REQUIRE_FALSE(res.allowed);
    REQUIRE(res.window_title == "1Password - Vault");

    jarvis::vision::DxgiCapture capture;
    const auto frame = capture.capture_frame(&filter);
    REQUIRE_FALSE(frame.ok);
    REQUIRE(frame.blocked_by_privacy);
}

TEST_CASE("Phase 5: AppController cleans up pending jarvis_vision_<epoch>.bmp on epoch cancel and shutdown",
          "[phase5][vision][cleanup]") {
    jarvis::AppController controller;
    std::error_code ec;
    const auto tmp_dir = std::filesystem::temp_directory_path(ec);
    REQUIRE_FALSE(ec);

    const std::uint64_t epoch1 = controller.active_epoch();
    const auto bmp1 = tmp_dir / ("jarvis_vision_" + std::to_string(epoch1) + ".bmp");
    {
        std::ofstream out(bmp1, std::ios::binary | std::ios::trunc);
        out << "BM";
    }
    REQUIRE(std::filesystem::exists(bmp1));
    controller.register_vision_bmp_for_test(epoch1, bmp1);

    const std::uint64_t epoch2 = controller.advance_epoch_for_test();
    REQUIRE(epoch2 > epoch1);
    const bool bmp1_exists_after_cancel = std::filesystem::exists(bmp1);
    std::filesystem::remove(bmp1, ec);
    REQUIRE_FALSE(bmp1_exists_after_cancel);

    const auto bmp2 = tmp_dir / ("jarvis_vision_" + std::to_string(epoch2) + ".bmp");
    {
        std::ofstream out(bmp2, std::ios::binary | std::ios::trunc);
        out << "BM";
    }
    REQUIRE(std::filesystem::exists(bmp2));
    controller.register_vision_bmp_for_test(epoch2, bmp2);

    controller.shutdown();
    const bool bmp2_exists_after_shutdown = std::filesystem::exists(bmp2);
    std::filesystem::remove(bmp2, ec);
    REQUIRE_FALSE(bmp2_exists_after_shutdown);
}
