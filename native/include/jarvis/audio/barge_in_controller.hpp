#pragma once

#include "jarvis/audio/wasapi_render.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::audio {

/// Global Push-To-Talk hotkey listener and atomic epoch_id barge-in coordinator.
/// Uses a dedicated Win32 GetMessageW loop (zero polling).
class BargeInController {
public:
    using BargeInCallback = std::function<void(std::uint64_t new_epoch_id)>;

    static constexpr int kHotkeyId = 1;

    explicit BargeInController(WasapiRender& render, BargeInCallback on_barge_in = {}) noexcept;
    ~BargeInController();

    BargeInController(const BargeInController&) = delete;
    BargeInController& operator=(const BargeInController&) = delete;

    /// Starts the global hotkey listener thread (default: Ctrl+Space).
    [[nodiscard]] bool start(UINT modifiers = MOD_CONTROL | MOD_NOREPEAT, UINT vk = VK_SPACE);
    void stop();

    /// Increments active_epoch_, flushes WASAPI render, and emits the barge-in callback.
    [[nodiscard]] std::uint64_t trigger_barge_in() noexcept;

    /// Advances active_epoch_ monotonically without flushing render (used on wake-word onset).
    [[nodiscard]] std::uint64_t advance_epoch() noexcept;

    [[nodiscard]] std::uint64_t active_epoch() const noexcept;
    [[nodiscard]] const std::atomic<std::uint64_t>& active_epoch_atomic() const noexcept;
    [[nodiscard]] bool is_listening() const noexcept;

private:
    void hotkey_thread_proc(UINT modifiers, UINT vk);

    WasapiRender& render_;
    BargeInCallback on_barge_in_;
    std::atomic<std::uint64_t> active_epoch_{1};
    std::atomic<DWORD> thread_id_{0};
    std::atomic<bool> listening_{false};
    HANDLE ready_event_{nullptr};
    std::jthread thread_;
};

}  // namespace jarvis::audio
