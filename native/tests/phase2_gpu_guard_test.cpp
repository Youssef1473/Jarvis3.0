#include "jarvis/guard/gpu_guard.hpp"
#include "jarvis/guard/process_watcher.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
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
