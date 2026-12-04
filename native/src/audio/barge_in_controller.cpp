#include "jarvis/audio/barge_in_controller.hpp"

#include <utility>

namespace jarvis::audio {

BargeInController::BargeInController(
    WasapiRender& render,
    BargeInCallback on_barge_in) noexcept
    : render_(render), on_barge_in_(std::move(on_barge_in)) {}

BargeInController::~BargeInController() {
    stop();
}

bool BargeInController::start(UINT modifiers, UINT vk) {
    if (listening_.load(std::memory_order_acquire)) {
        return true;
    }

    ready_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ready_event_ == nullptr) {
        return false;
    }

    thread_ = std::jthread([this, modifiers, vk]() { hotkey_thread_proc(modifiers, vk); });
    ::WaitForSingleObject(ready_event_, INFINITE);
    ::CloseHandle(ready_event_);
    ready_event_ = nullptr;

    return listening_.load(std::memory_order_acquire);
}

void BargeInController::stop() {
    const DWORD tid = thread_id_.load(std::memory_order_acquire);
    if (tid != 0) {
        ::PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    thread_id_.store(0, std::memory_order_release);
    listening_.store(false, std::memory_order_release);
}

std::uint64_t BargeInController::advance_epoch() noexcept {
    return active_epoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

std::uint64_t BargeInController::trigger_barge_in() noexcept {
    const std::uint64_t next_epoch = advance_epoch();
    render_.flush_and_reset();
    if (on_barge_in_) {
        try {
            on_barge_in_(next_epoch);
        } catch (...) {
        }
    }
    return next_epoch;
}

std::uint64_t BargeInController::active_epoch() const noexcept {
    return active_epoch_.load(std::memory_order_acquire);
}

const std::atomic<std::uint64_t>& BargeInController::active_epoch_atomic() const noexcept {
    return active_epoch_;
}

bool BargeInController::is_listening() const noexcept {
    return listening_.load(std::memory_order_acquire);
}

void BargeInController::hotkey_thread_proc(UINT modifiers, UINT vk) {
    // Force message queue creation before signaling ready_event_.
    MSG msg{};
    ::PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    thread_id_.store(::GetCurrentThreadId(), std::memory_order_release);

    const BOOL registered = ::RegisterHotKey(nullptr, kHotkeyId, modifiers, vk);
    listening_.store(registered != FALSE, std::memory_order_release);
    if (ready_event_ != nullptr) {
        ::SetEvent(ready_event_);
    }

    if (!registered) {
        return;
    }

    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_HOTKEY && msg.wParam == static_cast<WPARAM>(kHotkeyId)) {
            (void)trigger_barge_in();
        }
    }

    ::UnregisterHotKey(nullptr, kHotkeyId);
    listening_.store(false, std::memory_order_release);
}

}  // namespace jarvis::audio
