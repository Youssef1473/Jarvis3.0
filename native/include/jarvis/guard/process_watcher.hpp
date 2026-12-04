#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::guard {

struct GpuGuardConfig {
    std::uint64_t vram_threshold_mb{1200};
    double vram_poll_hz{0.5};
    std::uint32_t cooldown_seconds{10};
};

/// Event-driven WMI process creation & termination watcher matched in O(1)
/// against an unordered_set loaded from config/gpu_watchlist.json.
class ProcessWatcher {
public:
    using ProcessEventCallback = std::function<void(
        bool started,
        std::wstring_view exe_name,
        std::uint32_t pid)>;

    explicit ProcessWatcher(ProcessEventCallback on_event = {}) noexcept;
    ~ProcessWatcher();

    ProcessWatcher(const ProcessWatcher&) = delete;
    ProcessWatcher& operator=(const ProcessWatcher&) = delete;

    [[nodiscard]] bool load_watchlist(const std::filesystem::path& watchlist_json);
    [[nodiscard]] bool start();
    void stop();

    /// Deterministic test/injection entry points (O(1) watchlist lookup).
    void notify_process_started(std::wstring_view exe_name, std::uint32_t pid);
    void notify_process_exited(std::wstring_view exe_name, std::uint32_t pid);

    [[nodiscard]] bool is_watchlisted(std::wstring_view exe_name) const;
    [[nodiscard]] bool is_running() const noexcept;
    [[nodiscard]] std::size_t watchlist_size() const;
    [[nodiscard]] std::string_view backend_mode() const noexcept;
    [[nodiscard]] GpuGuardConfig gpu_guard_config() const;

private:
    enum class BackendMode : std::uint8_t {
        Unavailable,
        WmiTrace,
        WmiInstancePolling,
    };

    void wmi_thread_proc(std::promise<bool> startup_promise);
    static std::wstring to_lower_ascii(std::wstring_view s);

    ProcessEventCallback on_event_;
    mutable std::shared_mutex watchlist_mu_;
    std::unordered_set<std::wstring> watchlist_;
    GpuGuardConfig gpu_guard_config_{};
    HANDLE stop_event_{nullptr};
    std::jthread thread_;
    std::atomic<bool> running_{false};
    std::atomic<BackendMode> backend_mode_{BackendMode::Unavailable};
};

}  // namespace jarvis::guard
