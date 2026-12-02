#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::guard {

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
    [[nodiscard]] std::size_t watchlist_size() const noexcept;

private:
    void wmi_thread_proc();
    static std::wstring to_lower_ascii(std::wstring_view s);

    ProcessEventCallback on_event_;
    std::unordered_set<std::wstring> watchlist_;
    HANDLE stop_event_{nullptr};
    std::jthread thread_;
    std::atomic<bool> running_{false};
};

}  // namespace jarvis::guard
