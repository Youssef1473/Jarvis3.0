#include "jarvis/guard/gpu_guard.hpp"
#include "jarvis/guard/process_watcher.hpp"
#include "jarvis/guard/vram_monitor.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

std::filesystem::path find_config_file(const std::string& filename) {
    for (const auto& candidate : {
             std::filesystem::path("config") / filename,
             std::filesystem::path("..") / "config" / filename,
             std::filesystem::path("..") / ".." / "config" / filename,
         }) {
        if (std::filesystem::exists(candidate)) {
            return candidate;
        }
    }
    return {};
}

}  // namespace

TEST_CASE("Phase 2: GPU Guard transitions, alt-tab latch, and 10s cooldown hysteresis",
          "[phase2][gpu_guard]") {
    std::vector<std::string> emitted_controls;
    bool vram_drained = false;

    jarvis::guard::GpuGuard guard(
        [&](const std::string& json_utf8) {
            emitted_controls.push_back(json_utf8);
        },
        [&]() {
            vram_drained = true;
        },
        jarvis::guard::GpuGuard::kDefaultCooldown);

    jarvis::guard::ProcessWatcher watcher([&](bool started, std::wstring_view, std::uint32_t pid) {
        if (started) {
            guard.on_watchlist_process_started(pid);
        } else {
            guard.on_watchlist_process_exited(pid);
        }
    });

    const std::filesystem::path watchlist_path = find_config_file("gpu_watchlist.json");
    REQUIRE_FALSE(watchlist_path.empty());
    REQUIRE(watcher.load_watchlist(watchlist_path));
    REQUIRE(watcher.is_watchlisted(L"Cyberpunk2077.exe"));
    REQUIRE_FALSE(watcher.is_watchlisted(L"notepad.exe"));

    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::LocalReady);

    const auto t_start = std::chrono::steady_clock::now();
    watcher.notify_process_started(L"cyberpunk2077.exe", 4242);
    const auto t_drained = std::chrono::steady_clock::now();
    const double drain_ms =
        std::chrono::duration<double, std::milli>(t_drained - t_start).count();

    REQUIRE(drain_ms < 2000.0);
    REQUIRE(vram_drained);
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::ZeroVramStandby);
    REQUIRE_FALSE(emitted_controls.empty());

    const auto first_msg = nlohmann::json::parse(emitted_controls.front());
    REQUIRE(first_msg["type"] == "gpu_guard");
    REQUIRE(first_msg["mode"] == "zero_vram");

    // Alt-tabbing / window focus changes MUST NOT clear ZERO_VRAM_STANDBY.
    guard.on_window_focus_changed(true);
    guard.on_window_focus_changed(false);
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::ZeroVramStandby);

    watcher.notify_process_exited(L"cyberpunk2077.exe", 4242);
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::Cooldown);

    const auto exit_time = std::chrono::steady_clock::now();
    guard.evaluate_cooldown(exit_time + std::chrono::seconds(9));
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::Cooldown);

    guard.evaluate_cooldown(exit_time + std::chrono::seconds(11));
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::LocalReady);

    const auto last_msg = nlohmann::json::parse(emitted_controls.back());
    REQUIRE(last_msg["type"] == "gpu_guard");
    REQUIRE(last_msg["mode"] == "local_ready");
}

TEST_CASE("Phase 2: Live Win32 waitable timer automatically clears Cooldown -> LocalReady",
          "[phase2][gpu_guard][timer]") {
    std::mutex mu;
    std::condition_variable cv;
    bool local_ready_emitted = false;

    jarvis::guard::GpuGuard guard(
        [&](const std::string& json_utf8) {
            const auto doc = nlohmann::json::parse(json_utf8, nullptr, false);
            if (doc.value("mode", std::string{}) == "local_ready") {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    local_ready_emitted = true;
                }
                cv.notify_all();
            }
        },
        {},
        std::chrono::milliseconds(150));

    guard.on_watchlist_process_started(9001);
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::ZeroVramStandby);

    guard.on_window_focus_changed(true);
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::ZeroVramStandby);

    guard.on_watchlist_process_exited(9001);
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::Cooldown);

    std::unique_lock<std::mutex> lock(mu);
    const bool woke = cv.wait_for(
        lock,
        std::chrono::seconds(2),
        [&]() { return local_ready_emitted; });
    REQUIRE(woke);
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::LocalReady);
}

TEST_CASE("Phase 2: VramMonitor uses system-wide telemetry and drives GpuGuard on threshold breach",
          "[phase2][vram_monitor][telemetry]") {
    jarvis::guard::VramMonitor probe_monitor(1200);
    const std::string_view backend = probe_monitor.telemetry_backend();
    REQUIRE(backend != "dxgi_process_local");
    REQUIRE((backend == "nvml" || backend == "pdh" || backend == "unavailable"));

    // Verify sample_used_mb() is callable without throwing or crashing.
    const std::uint64_t live_mb = probe_monitor.sample_used_mb();
    (void)live_mb;

    // Injected-sampler integration check: external VRAM usage above threshold_mb
    // drives GpuGuard through DrainingVram -> ZeroVramStandby.
    std::mutex mu;
    std::condition_variable cv;
    bool drained = false;
    bool standby_emitted = false;

    jarvis::guard::GpuGuard guard(
        [&](const std::string& json_utf8) {
            const auto doc = nlohmann::json::parse(json_utf8, nullptr, false);
            if (doc.value("mode", std::string{}) == "zero_vram") {
                {
                    std::lock_guard<std::mutex> lock(mu);
                    standby_emitted = true;
                }
                cv.notify_all();
            }
        },
        [&]() {
            {
                std::lock_guard<std::mutex> lock(mu);
                drained = true;
            }
            cv.notify_all();
        },
        std::chrono::milliseconds(150));

    std::atomic<std::uint64_t> simulated_external_vram_mb{1500};
    jarvis::guard::VramMonitor monitor(
        1200,
        [&](std::uint64_t used_mb, bool over_threshold) {
            guard.on_vram_sample(used_mb, over_threshold);
        },
        [&]() -> std::uint64_t {
            return simulated_external_vram_mb.load(std::memory_order_acquire);
        });

    REQUIRE(monitor.start(40));
    {
        std::unique_lock<std::mutex> lock(mu);
        const bool entered = cv.wait_for(
            lock,
            std::chrono::seconds(2),
            [&]() { return standby_emitted && drained; });
        REQUIRE(entered);
        REQUIRE(drained);
    }
    const auto standby_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (guard.state() != jarvis::guard::GpuGuardState::ZeroVramStandby &&
           std::chrono::steady_clock::now() < standby_deadline) {
        std::this_thread::yield();
    }
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::ZeroVramStandby);

    // Dropping external VRAM below threshold transitions to Cooldown -> LocalReady.
    simulated_external_vram_mb.store(200, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (guard.state() != jarvis::guard::GpuGuardState::LocalReady &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    monitor.stop();
    REQUIRE(guard.state() == jarvis::guard::GpuGuardState::LocalReady);
}

TEST_CASE("Phase 2: ProcessWatcher COM lifetime safety, thread-safe watchlist, and non-elevated WMI fallback",
          "[phase2][process_watcher][com_safety]") {
    // 1. Repeated start/stop cycles must not crash/AV on CoUninitialize() and must report an active backend.
    for (int cycle = 0; cycle < 5; ++cycle) {
        jarvis::guard::ProcessWatcher watcher;
        REQUIRE(watcher.start());
        const std::string_view mode = watcher.backend_mode();
        REQUIRE((mode == "wmi_trace" || mode == "wmi_instance_polling"));
        watcher.stop();
        REQUIRE_FALSE(watcher.is_running());
    }

    // 2. Concurrent load_watchlist() + is_watchlisted() without race/UB.
    const std::filesystem::path temp_watchlist =
        std::filesystem::temp_directory_path() / "jarvis_phase2_com_safety_watchlist.json";
    {
        std::ofstream out(temp_watchlist, std::ios::trunc);
        REQUIRE(out.is_open());
        out << R"({"watchlist_executables":["ping.exe","Cyberpunk2077.exe"]})";
    }

    {
        jarvis::guard::ProcessWatcher concurrent_watcher;
        REQUIRE(concurrent_watcher.load_watchlist(temp_watchlist));

        std::atomic<bool> start_flag{false};
        std::vector<std::thread> workers;
        for (int w = 0; w < 2; ++w) {
            workers.emplace_back([&]() {
                while (!start_flag.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 50; ++i) {
                    (void)concurrent_watcher.load_watchlist(temp_watchlist);
                }
            });
        }
        for (int r = 0; r < 4; ++r) {
            workers.emplace_back([&]() {
                while (!start_flag.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 200; ++i) {
                    (void)concurrent_watcher.is_watchlisted(L"ping.exe");
                    (void)concurrent_watcher.watchlist_size();
                }
            });
        }
        start_flag.store(true, std::memory_order_release);
        for (auto& t : workers) {
            t.join();
        }
        REQUIRE(concurrent_watcher.is_watchlisted(L"ping.exe"));
    }

    // 3. Spawn a brief watchlisted dummy process and verify on_start and on_exit callbacks fire.
    std::mutex mu;
    std::condition_variable cv;
    bool start_fired = false;
    bool exit_fired = false;
    std::uint32_t observed_start_pid = 0;
    std::uint32_t observed_exit_pid = 0;

    jarvis::guard::ProcessWatcher live_watcher(
        [&](bool started, std::wstring_view exe_name, std::uint32_t pid) {
            (void)exe_name;
            std::lock_guard<std::mutex> lock(mu);
            if (started) {
                start_fired = true;
                observed_start_pid = pid;
            } else {
                exit_fired = true;
                observed_exit_pid = pid;
            }
            cv.notify_all();
        });
    REQUIRE(live_watcher.load_watchlist(temp_watchlist));
    REQUIRE(live_watcher.start());

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring cmdline = L"ping.exe -n 10 127.0.0.1";
    const BOOL created = ::CreateProcessW(
        L"C:\\Windows\\System32\\ping.exe",
        cmdline.data(),
        nullptr,
        nullptr,
        FALSE,
        CREATE_NO_WINDOW,
        nullptr,
        nullptr,
        &si,
        &pi);
    REQUIRE(created == TRUE);
    const std::uint32_t child_pid = pi.dwProcessId;

    {
        std::unique_lock<std::mutex> lock(mu);
        const bool got_start = cv.wait_for(lock, std::chrono::seconds(5), [&]() {
            return start_fired && observed_start_pid == child_pid;
        });
        REQUIRE(got_start);
    }

    ::TerminateProcess(pi.hProcess, 0);
    ::WaitForSingleObject(pi.hProcess, 2000);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(pi.hThread);

    {
        std::unique_lock<std::mutex> lock(mu);
        const bool got_exit = cv.wait_for(lock, std::chrono::seconds(5), [&]() {
            return exit_fired && observed_exit_pid == child_pid;
        });
        REQUIRE(got_exit);
    }

    live_watcher.stop();
    std::error_code ec;
    std::filesystem::remove(temp_watchlist, ec);
}

TEST_CASE("Phase 2: ProcessWatcher parses vram_threshold_mb, vram_poll_hz, and cooldown_seconds from gpu_watchlist.json",
          "[phase2][gpu_guard][cfg01]") {
    const std::filesystem::path temp_watchlist =
        std::filesystem::temp_directory_path() / "jarvis_cfg01_watchlist_test.json";
    {
        std::ofstream out(temp_watchlist, std::ios::trunc);
        REQUIRE(out.is_open());
        out << R"({
            "watchlist_executables": ["blender.exe"],
            "vram_threshold_mb": 2048,
            "vram_poll_hz": 2.0,
            "cooldown_seconds": 15
        })";
    }

    jarvis::guard::ProcessWatcher watcher;
    REQUIRE(watcher.load_watchlist(temp_watchlist));

    std::error_code ec;
    std::filesystem::remove(temp_watchlist, ec);

    const auto cfg = watcher.gpu_guard_config();
    REQUIRE(cfg.vram_threshold_mb == 2048);
    REQUIRE(cfg.vram_poll_hz == 2.0);
    REQUIRE(cfg.cooldown_seconds == 15);
}
