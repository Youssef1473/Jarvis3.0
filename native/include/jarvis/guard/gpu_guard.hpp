#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::guard {

enum class GpuGuardState : std::uint8_t {
    LocalReady = 0,
    DrainingVram = 1,
    ZeroVramStandby = 2,
    Cooldown = 3,
};

/// State machine: LOCAL_READY -> DRAINING_VRAM -> ZERO_VRAM_STANDBY -> COOLDOWN (10 s hysteresis).
/// Arms a real Win32 CreateWaitableTimerW upon entering Cooldown so evaluate_cooldown() fires
/// automatically without polling. Never clears ZERO_VRAM_STANDBY on window focus / alt-tab events.
class GpuGuard {
public:
    using Clock = std::chrono::steady_clock;
    using ControlEmitCallback = std::function<void(const std::string& json_utf8)>;
    using VramDrainCallback = std::function<void()>;

    static constexpr std::chrono::seconds kDefaultCooldown{10};

    explicit GpuGuard(
        ControlEmitCallback on_emit_control = {},
        VramDrainCallback on_drain_vram = {},
        std::chrono::milliseconds cooldown_duration = kDefaultCooldown) noexcept;
    ~GpuGuard();

    GpuGuard(const GpuGuard&) = delete;
    GpuGuard& operator=(const GpuGuard&) = delete;

    void on_watchlist_process_started(std::uint32_t pid);
    void on_watchlist_process_exited(std::uint32_t pid);
    void on_vram_sample(std::uint64_t used_mb, bool over_threshold);

    /// Explicitly ignored for GPU Guard state: alt-tabbing to Jarvis must never clear standby.
    void on_window_focus_changed(bool focused) noexcept;

    /// Evaluates whether the 10-second cooldown hysteresis has elapsed.
    void evaluate_cooldown(Clock::time_point now = Clock::now());
    void set_cooldown_duration(std::chrono::milliseconds cooldown_duration) noexcept;

    [[nodiscard]] GpuGuardState state() const noexcept;
    [[nodiscard]] std::size_t active_watchlist_count() const noexcept;
    [[nodiscard]] bool is_zero_vram_active() const noexcept;

private:
    void timer_thread_proc();
    void arm_cooldown_timer_locked(std::chrono::milliseconds delay);
    void cancel_cooldown_timer_locked();
    void enter_standby_locked();
    void maybe_enter_cooldown_locked(Clock::time_point now);
    void emit_mode(const char* mode);

    ControlEmitCallback on_emit_control_;
    VramDrainCallback on_drain_vram_;
    std::chrono::milliseconds cooldown_duration_;

    mutable std::mutex mu_;
    std::atomic<GpuGuardState> state_{GpuGuardState::LocalReady};
    std::unordered_set<std::uint32_t> active_pids_;
    bool vram_over_threshold_{false};
    Clock::time_point cooldown_started_at_{};

    HANDLE stop_event_{nullptr};
    HANDLE cooldown_timer_{nullptr};
    std::jthread timer_thread_;
};

}  // namespace jarvis::guard
