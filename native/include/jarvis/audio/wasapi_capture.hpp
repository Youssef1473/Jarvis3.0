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

/// Event-driven shared-mode WASAPI capture producing 16 kHz mono int16_t PCM.
/// Runs on an MMCSS "Pro Audio" thread with zero heap allocations in the audio loop.
/// Signals an optional lock-free data_ready_event_ whenever new frames are pushed.
class WasapiCapture {
public:
    static constexpr std::uint32_t kSampleRate = 16000;
    static constexpr std::uint16_t kChannels = 1;

    explicit WasapiCapture(
        SpscRingBuffer<std::int16_t>& output_ring,
        HANDLE data_ready_event = nullptr) noexcept;
    ~WasapiCapture();

    WasapiCapture(const WasapiCapture&) = delete;
    WasapiCapture& operator=(const WasapiCapture&) = delete;

    void set_data_ready_event(HANDLE event) noexcept;

    [[nodiscard]] bool start();
    void stop();
    [[nodiscard]] bool is_running() const noexcept;
    [[nodiscard]] std::uint64_t dropped_samples() const noexcept;

private:
    void capture_thread_proc();

    SpscRingBuffer<std::int16_t>& output_ring_;
    std::atomic<HANDLE> data_ready_event_{nullptr};
    HANDLE stop_event_{nullptr};
    HANDLE audio_event_{nullptr};
    std::jthread thread_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> dropped_samples_{0};
};

}  // namespace jarvis::audio
