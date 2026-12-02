#pragma once

#include "jarvis/audio/spsc_ring_buffer.hpp"

#include <atomic>
#include <cstdint>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::audio {

/// Event-driven WASAPI playback reading from a playback SPSC ring buffer.
/// Single-consumer safe: flush_and_reset() sets flush_requested_ and wakes
/// render_thread_proc() via wake_event_ so input_ring_.clear() runs exclusively
/// on the consumer thread.
class WasapiRender {
public:
    static constexpr std::uint32_t kDefaultSampleRate = 24000;
    static constexpr std::uint16_t kChannels = 1;

    explicit WasapiRender(
        SpscRingBuffer<std::int16_t>& input_ring,
        std::uint32_t sample_rate = kDefaultSampleRate) noexcept;
    ~WasapiRender();

    WasapiRender(const WasapiRender&) = delete;
    WasapiRender& operator=(const WasapiRender&) = delete;

    [[nodiscard]] bool start();
    void stop();

    /// Blocks until render_thread_proc() finishes COM/WASAPI initialization.
    [[nodiscard]] bool wait_until_ready(DWORD timeout_ms = 5000) const noexcept;

    /// Non-blocking barge-in request: sets flush_requested_ and signals wake_event_.
    void flush_and_reset() noexcept;

    /// Signals render_thread_proc() that new PCM frames are available for active epoch.
    void notify_audio_ready() noexcept;

    [[nodiscard]] bool is_running() const noexcept;
    [[nodiscard]] bool has_audio_device() const noexcept;
    [[nodiscard]] bool is_stream_paused() const noexcept;
    [[nodiscard]] std::uint64_t flush_count() const noexcept;

private:
    void render_thread_proc();

    SpscRingBuffer<std::int16_t>& input_ring_;
    std::uint32_t sample_rate_;
    HANDLE stop_event_{nullptr};
    HANDLE wake_event_{nullptr};
    HANDLE audio_event_{nullptr};
    HANDLE ready_event_{nullptr};
    std::jthread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> has_audio_device_{false};
    std::atomic<bool> flush_requested_{false};
    std::atomic<bool> stream_paused_{false};
    std::atomic<std::uint64_t> flush_count_{0};
};

}  // namespace jarvis::audio
