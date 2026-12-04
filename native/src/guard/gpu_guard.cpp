#include "jarvis/guard/gpu_guard.hpp"

#include <nlohmann/json.hpp>

#include <utility>

namespace jarvis::guard {

GpuGuard::GpuGuard(
    ControlEmitCallback on_emit_control,
    VramDrainCallback on_drain_vram,
    std::chrono::milliseconds cooldown_duration) noexcept
    : on_emit_control_(std::move(on_emit_control)),
      on_drain_vram_(std::move(on_drain_vram)),
      cooldown_duration_(cooldown_duration) {
    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    cooldown_timer_ = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (stop_event_ != nullptr && cooldown_timer_ != nullptr) {
        timer_thread_ = std::jthread([this]() { timer_thread_proc(); });
    }
}

GpuGuard::~GpuGuard() {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (timer_thread_.joinable()) {
        timer_thread_.join();
    }
    if (cooldown_timer_ != nullptr) {
        ::CloseHandle(cooldown_timer_);
        cooldown_timer_ = nullptr;
    }
    if (stop_event_ != nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
}

void GpuGuard::timer_thread_proc() {
    const HANDLE wait_handles[2] = {stop_event_, cooldown_timer_};
    while (true) {
        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_FAILED) {
            break;
        }
        evaluate_cooldown(Clock::now());
    }
}

void GpuGuard::arm_cooldown_timer_locked(std::chrono::milliseconds delay) {
    if (cooldown_timer_ == nullptr) {
        return;
    }
    LARGE_INTEGER due_time{};
    const auto ms = std::max<std::int64_t>(1, delay.count());
    due_time.QuadPart = -ms * 10000LL;  // relative time in 100-ns intervals
    (void)::SetWaitableTimer(cooldown_timer_, &due_time, 0, nullptr, nullptr, FALSE);
}

void GpuGuard::cancel_cooldown_timer_locked() {
    if (cooldown_timer_ != nullptr) {
        (void)::CancelWaitableTimer(cooldown_timer_);
    }
}

void GpuGuard::on_watchlist_process_started(std::uint32_t pid) {
    std::lock_guard<std::mutex> lock(mu_);
    active_pids_.insert(pid);
    enter_standby_locked();
}

void GpuGuard::on_watchlist_process_exited(std::uint32_t pid) {
    std::lock_guard<std::mutex> lock(mu_);
    active_pids_.erase(pid);
    maybe_enter_cooldown_locked(Clock::now());
}

void GpuGuard::on_vram_sample(std::uint64_t, bool over_threshold) {
    std::lock_guard<std::mutex> lock(mu_);
    vram_over_threshold_ = over_threshold;
    if (over_threshold) {
        enter_standby_locked();
    } else {
        maybe_enter_cooldown_locked(Clock::now());
    }
}

void GpuGuard::on_window_focus_changed(bool) noexcept {
    // Intentionally a no-op: window focus or alt-tab must never exit ZERO_VRAM_STANDBY.
}

void GpuGuard::evaluate_cooldown(Clock::time_point now) {
    bool became_ready = false;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (state_.load(std::memory_order_acquire) != GpuGuardState::Cooldown) {
            return;
        }
        if (!active_pids_.empty() || vram_over_threshold_) {
            state_.store(GpuGuardState::ZeroVramStandby, std::memory_order_release);
            return;
        }
        const auto elapsed = now - cooldown_started_at_;
        if (elapsed >= cooldown_duration_) {
            state_.store(GpuGuardState::LocalReady, std::memory_order_release);
            became_ready = true;
        } else {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(cooldown_duration_ - elapsed) +
                std::chrono::milliseconds(1);
            arm_cooldown_timer_locked(remaining);
        }
    }
    if (became_ready) {
        emit_mode("local_ready");
    }
}

void GpuGuard::set_cooldown_duration(std::chrono::milliseconds cooldown_duration) noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    cooldown_duration_ = cooldown_duration;
}

GpuGuardState GpuGuard::state() const noexcept {
    return state_.load(std::memory_order_acquire);
}

std::size_t GpuGuard::active_watchlist_count() const noexcept {
    std::lock_guard<std::mutex> lock(mu_);
    return active_pids_.size();
}

bool GpuGuard::is_zero_vram_active() const noexcept {
    const GpuGuardState s = state_.load(std::memory_order_acquire);
    return s != GpuGuardState::LocalReady;
}

void GpuGuard::enter_standby_locked() {
    const GpuGuardState cur = state_.load(std::memory_order_acquire);
    if (cur == GpuGuardState::ZeroVramStandby) {
        return;
    }
    if (cur == GpuGuardState::Cooldown) {
        cancel_cooldown_timer_locked();
        if (on_drain_vram_) {
            on_drain_vram_();
        }
        state_.store(GpuGuardState::ZeroVramStandby, std::memory_order_release);
        return;
    }

    state_.store(GpuGuardState::DrainingVram, std::memory_order_release);
    emit_mode("zero_vram");
    if (on_drain_vram_) {
        on_drain_vram_();
    }
    state_.store(GpuGuardState::ZeroVramStandby, std::memory_order_release);
}

void GpuGuard::maybe_enter_cooldown_locked(Clock::time_point now) {
    if (!active_pids_.empty() || vram_over_threshold_) {
        return;
    }
    if (state_.load(std::memory_order_acquire) == GpuGuardState::ZeroVramStandby) {
        cooldown_started_at_ = now;
        state_.store(GpuGuardState::Cooldown, std::memory_order_release);
        arm_cooldown_timer_locked(cooldown_duration_);
    }
}

void GpuGuard::emit_mode(const char* mode) {
    if (on_emit_control_) {
        nlohmann::json msg{
            {"type", "gpu_guard"},
            {"mode", mode},
        };
        on_emit_control_(msg.dump());
    }
}

}  // namespace jarvis::guard
