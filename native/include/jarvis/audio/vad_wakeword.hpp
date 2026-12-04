#pragma once

#include "jarvis/audio/spsc_ring_buffer.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::audio {

enum class CaptureState : std::uint8_t {
    Idle = 0,
    StreamingSpeech = 1,
};

struct WakeWordSpec {
    std::string id;
    std::string phrase;
    std::filesystem::path model_path;
    float threshold{0.55f};
    bool enabled{true};
};

struct WakeWordConfig {
    std::filesystem::path vad_model_path;
    float vad_threshold{0.50f};
    std::vector<WakeWordSpec> wake_words;
};

struct VadRuntimeStatus {
    bool onnx_compiled{false};
    bool vad_model_loaded{false};
    std::size_t wakeword_models_loaded{0};
    bool degraded{false};
};

/// Consumes 16 kHz mono frames from capture SPSC ring buffer.
/// Runs Silero VAD (ONNX Runtime C++) first; invokes multi-keyword ONNX spotter
/// only when speech probability exceeds vad_threshold.
class VadWakeword {
public:
    static constexpr std::size_t kVadFrameSamples = 512;  // 32 ms @ 16 kHz

    using StateCallback = std::function<void(CaptureState state, const std::string& trigger_id)>;
    using SpeechFrameCallback = std::function<void(const std::int16_t* samples, std::size_t count)>;

    explicit VadWakeword(
        SpscRingBuffer<std::int16_t>& capture_ring,
        StateCallback on_state_change = {},
        SpeechFrameCallback on_speech_frame = {}) noexcept;
    ~VadWakeword();

    VadWakeword(const VadWakeword&) = delete;
    VadWakeword& operator=(const VadWakeword&) = delete;

    [[nodiscard]] bool load_config(const std::filesystem::path& wake_words_json);
    [[nodiscard]] bool start();
    void stop();

    /// Signals new audio availability without polling.
    void notify_audio_ready() noexcept;
    [[nodiscard]] HANDLE data_event_handle() const noexcept { return data_event_; }

    /// Forces transition to StreamingSpeech on PTT press or back to Idle on cancel/end.
    void on_ptt_pressed() noexcept;
    void reset_to_idle() noexcept;

    [[nodiscard]] CaptureState state() const noexcept;
    [[nodiscard]] std::uint64_t vad_invocations() const noexcept;
    [[nodiscard]] std::uint64_t wakeword_invocations() const noexcept;
    [[nodiscard]] std::uint64_t utterance_bytes() const noexcept;
    [[nodiscard]] VadRuntimeStatus status() const noexcept;

private:
    struct OnnxRuntimeState;

    void worker_thread_proc();
    [[nodiscard]] float evaluate_vad(const float* samples, std::size_t count) noexcept;
    [[nodiscard]] std::string evaluate_wakewords(const float* samples, std::size_t count) noexcept;

    SpscRingBuffer<std::int16_t>& capture_ring_;
    StateCallback on_state_change_;
    SpeechFrameCallback on_speech_frame_;

    WakeWordConfig config_{};
    std::unique_ptr<OnnxRuntimeState> ort_state_;

    std::atomic<CaptureState> state_{CaptureState::Idle};
    std::atomic<bool> reset_silence_requested_{false};
    std::atomic<std::uint64_t> vad_invocations_{0};
    std::atomic<std::uint64_t> wakeword_invocations_{0};
    std::atomic<std::uint64_t> utterance_bytes_{0};
    std::atomic<bool> vad_model_loaded_{false};
    std::atomic<std::size_t> wakeword_models_loaded_{0};
    std::atomic<bool> degraded_{true};
    std::atomic<bool> running_{false};

    HANDLE stop_event_{nullptr};
    HANDLE data_event_{nullptr};
    std::jthread thread_;
};

}  // namespace jarvis::audio
