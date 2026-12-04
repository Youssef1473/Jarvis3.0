#include "jarvis/audio/vad_wakeword.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <span>

#if (defined(JARVIS_ONNXRUNTIME_ENABLED) && JARVIS_ONNXRUNTIME_ENABLED) || \
    (!defined(JARVIS_ONNXRUNTIME_ENABLED) && __has_include(<onnxruntime_cxx_api.h>))
#include <onnxruntime_cxx_api.h>
#define JARVIS_HAS_ONNXRUNTIME 1
#else
#define JARVIS_HAS_ONNXRUNTIME 0
#endif

namespace jarvis::audio {

struct VadWakeword::OnnxRuntimeState {
#if JARVIS_HAS_ONNXRUNTIME
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "jarvis_vad_ww"};
    Ort::SessionOptions session_options{};
    std::unique_ptr<Ort::Session> vad_session;
    std::vector<std::unique_ptr<Ort::Session>> wakeword_sessions;
    std::vector<WakeWordSpec> active_wakewords;
    std::array<float, 2 * 1 * 128> vad_state{};
    std::array<std::int64_t, 1> sr_tensor{16000};
#endif
    bool initialized{false};
};

VadWakeword::VadWakeword(
    SpscRingBuffer<std::int16_t>& capture_ring,
    StateCallback on_state_change,
    SpeechFrameCallback on_speech_frame) noexcept
    : capture_ring_(capture_ring),
      on_state_change_(std::move(on_state_change)),
      on_speech_frame_(std::move(on_speech_frame)),
      ort_state_(std::make_unique<OnnxRuntimeState>()) {}

VadWakeword::~VadWakeword() {
    stop();
}

bool VadWakeword::load_config(const std::filesystem::path& wake_words_json) {
    std::ifstream in(wake_words_json);
    if (!in.is_open()) {
        return false;
    }

    nlohmann::json doc;
    try {
        in >> doc;
    } catch (...) {
        return false;
    }

    WakeWordConfig parsed{};
    if (doc.contains("vad") && doc["vad"].is_object()) {
        const auto& vad = doc["vad"];
        parsed.vad_model_path = vad.value("model_path", "models/silero_vad.onnx");
        parsed.vad_threshold = vad.value("threshold", 0.50f);
    }

    if (doc.contains("wake_words") && doc["wake_words"].is_array()) {
        for (const auto& entry : doc["wake_words"]) {
            if (!entry.is_object()) {
                continue;
            }
            WakeWordSpec spec{};
            spec.id = entry.value("id", "");
            spec.phrase = entry.value("phrase", "");
            spec.model_path = entry.value("model_path", "");
            spec.threshold = entry.value("threshold", 0.55f);
            spec.enabled = entry.value("enabled", true);
            if (!spec.id.empty() && spec.enabled) {
                parsed.wake_words.push_back(std::move(spec));
            }
        }
    }

    config_ = std::move(parsed);

    const auto resolve_model_path = [&wake_words_json](const std::filesystem::path& p) {
        if (p.empty()) {
            return p;
        }
        std::error_code ec;
        if (std::filesystem::exists(p, ec)) {
            return p;
        }
        if (p.is_relative() && wake_words_json.has_parent_path()) {
            const auto repo_rel = wake_words_json.parent_path().parent_path() / p;
            if (std::filesystem::exists(repo_rel, ec)) {
                return repo_rel;
            }
        }
        return p;
    };

    bool vad_loaded = false;
    std::size_t ww_loaded = 0;

#if JARVIS_HAS_ONNXRUNTIME
    ort_state_->session_options.SetIntraOpNumThreads(1);
    ort_state_->session_options.SetInterOpNumThreads(1);
    ort_state_->session_options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

    ort_state_->vad_session.reset();
    const std::filesystem::path vad_path = resolve_model_path(config_.vad_model_path);
    std::error_code ec;
    if (!vad_path.empty() && std::filesystem::exists(vad_path, ec)) {
        try {
            ort_state_->vad_session = std::make_unique<Ort::Session>(
                ort_state_->env,
                vad_path.c_str(),
                ort_state_->session_options);
            vad_loaded = (ort_state_->vad_session != nullptr);
        } catch (...) {
            ort_state_->vad_session.reset();
            vad_loaded = false;
        }
    }

    ort_state_->wakeword_sessions.clear();
    ort_state_->active_wakewords.clear();
    for (const auto& spec : config_.wake_words) {
        const std::filesystem::path ww_path = resolve_model_path(spec.model_path);
        if (!ww_path.empty() && std::filesystem::exists(ww_path, ec)) {
            try {
                ort_state_->wakeword_sessions.push_back(std::make_unique<Ort::Session>(
                    ort_state_->env,
                    ww_path.c_str(),
                    ort_state_->session_options));
                ort_state_->active_wakewords.push_back(spec);
            } catch (...) {
                // Skip invalid wake-word model; degraded status reflects missing models.
            }
        }
    }
    ww_loaded = ort_state_->wakeword_sessions.size();
    ort_state_->initialized = true;
#else
    (void)resolve_model_path;
#endif

    vad_model_loaded_.store(vad_loaded, std::memory_order_release);
    wakeword_models_loaded_.store(ww_loaded, std::memory_order_release);
    const bool is_degraded = (JARVIS_HAS_ONNXRUNTIME == 0) || !vad_loaded ||
                             (!config_.wake_words.empty() && ww_loaded == 0);
    degraded_.store(is_degraded, std::memory_order_release);

    return true;
}

bool VadWakeword::start() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    data_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (stop_event_ == nullptr || data_event_ == nullptr) {
        if (stop_event_ != nullptr) {
            ::CloseHandle(stop_event_);
            stop_event_ = nullptr;
        }
        if (data_event_ != nullptr) {
            ::CloseHandle(data_event_);
            data_event_ = nullptr;
        }
        return false;
    }

    running_.store(true, std::memory_order_release);
    thread_ = std::jthread([this]() { worker_thread_proc(); });
    return true;
}

void VadWakeword::stop() {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
    if (stop_event_ != nullptr) {
        ::CloseHandle(stop_event_);
        stop_event_ = nullptr;
    }
    if (data_event_ != nullptr) {
        ::CloseHandle(data_event_);
        data_event_ = nullptr;
    }
}

void VadWakeword::notify_audio_ready() noexcept {
    if (data_event_ != nullptr) {
        ::SetEvent(data_event_);
    }
}

void VadWakeword::on_ptt_pressed() noexcept {
    reset_silence_requested_.store(true, std::memory_order_release);
    utterance_bytes_.store(0, std::memory_order_release);
    if (on_state_change_) {
        try {
            on_state_change_(CaptureState::StreamingSpeech, "ptt");
        } catch (...) {
        }
    }
    state_.store(CaptureState::StreamingSpeech, std::memory_order_release);
}

void VadWakeword::reset_to_idle() noexcept {
    const CaptureState prev = state_.exchange(CaptureState::Idle, std::memory_order_acq_rel);
    if (prev != CaptureState::Idle && on_state_change_) {
        on_state_change_(CaptureState::Idle, "reset");
    }
}

CaptureState VadWakeword::state() const noexcept {
    return state_.load(std::memory_order_acquire);
}

std::uint64_t VadWakeword::vad_invocations() const noexcept {
    return vad_invocations_.load(std::memory_order_acquire);
}

std::uint64_t VadWakeword::wakeword_invocations() const noexcept {
    return wakeword_invocations_.load(std::memory_order_acquire);
}

std::uint64_t VadWakeword::utterance_bytes() const noexcept {
    return utterance_bytes_.load(std::memory_order_acquire);
}

void VadWakeword::worker_thread_proc() {
    std::array<std::int16_t, kVadFrameSamples> pcm_frame{};
    std::array<float, kVadFrameSamples> float_frame{};
    std::size_t accumulated = 0;
    std::size_t silence_frames = 0;
    constexpr std::size_t kHangoverSilenceFrames = 25;  // ~800 ms @ 32 ms/frame

    const HANDLE wait_handles[2] = {stop_event_, data_event_};

    while (true) {
        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_FAILED) {
            break;
        }

        while (true) {
            const std::size_t needed = kVadFrameSamples - accumulated;
            const std::size_t popped = capture_ring_.pop_bulk(
                std::span<std::int16_t>(pcm_frame.data() + accumulated, needed));
            if (popped == 0) {
                break;
            }
            accumulated += popped;
            if (accumulated < kVadFrameSamples) {
                break;
            }
            accumulated = 0;

            for (std::size_t i = 0; i < kVadFrameSamples; ++i) {
                float_frame[i] = static_cast<float>(pcm_frame[i]) / 32768.0f;
            }

            const float speech_prob = evaluate_vad(float_frame.data(), kVadFrameSamples);
            vad_invocations_.fetch_add(1, std::memory_order_release);

            const CaptureState cur = state_.load(std::memory_order_acquire);
            if (cur == CaptureState::Idle) {
                // Gate multi-keyword ONNX spotter strictly behind Silero VAD threshold.
                if (speech_prob >= config_.vad_threshold) {
                    wakeword_invocations_.fetch_add(1, std::memory_order_release);
                    const std::string hit = evaluate_wakewords(float_frame.data(), kVadFrameSamples);
                    if (!hit.empty()) {
                        reset_silence_requested_.store(false, std::memory_order_release);
                        silence_frames = 0;
                        utterance_bytes_.store(0, std::memory_order_release);
                        if (on_state_change_) {
                            on_state_change_(CaptureState::StreamingSpeech, hit);
                        }
                        state_.store(CaptureState::StreamingSpeech, std::memory_order_release);
                        if (on_speech_frame_) {
                            on_speech_frame_(pcm_frame.data(), kVadFrameSamples);
                            utterance_bytes_.fetch_add(
                                static_cast<std::uint64_t>(kVadFrameSamples * sizeof(std::int16_t)),
                                std::memory_order_acq_rel);
                        }
                    }
                }
            } else {
                if (on_speech_frame_) {
                    on_speech_frame_(pcm_frame.data(), kVadFrameSamples);
                    utterance_bytes_.fetch_add(
                        static_cast<std::uint64_t>(kVadFrameSamples * sizeof(std::int16_t)),
                        std::memory_order_acq_rel);
                }
                if (reset_silence_requested_.exchange(false, std::memory_order_acq_rel)) {
                    silence_frames = 0;
                }
                if (speech_prob < config_.vad_threshold) {
                    ++silence_frames;
                    if (silence_frames >= kHangoverSilenceFrames) {
                        silence_frames = 0;
                        reset_to_idle();
                    }
                } else {
                    silence_frames = 0;
                }
            }
        }
    }
}

float VadWakeword::evaluate_vad(const float* samples, std::size_t count) noexcept {
#if JARVIS_HAS_ONNXRUNTIME
    if (ort_state_ && ort_state_->vad_session) {
        try {
            Ort::MemoryInfo mem_info = Ort::MemoryInfo::CreateCpu(
                OrtArenaAllocator, OrtMemTypeDefault);
            const std::array<std::int64_t, 2> input_shape{1, static_cast<std::int64_t>(count)};
            const std::array<std::int64_t, 3> state_shape{2, 1, 128};
            const std::array<std::int64_t, 1> sr_shape{1};

            std::array<Ort::Value, 3> inputs{
                Ort::Value::CreateTensor<float>(
                    mem_info, const_cast<float*>(samples), count, input_shape.data(), input_shape.size()),
                Ort::Value::CreateTensor<float>(
                    mem_info, ort_state_->vad_state.data(), ort_state_->vad_state.size(), state_shape.data(), state_shape.size()),
                Ort::Value::CreateTensor<std::int64_t>(
                    mem_info, ort_state_->sr_tensor.data(), ort_state_->sr_tensor.size(), sr_shape.data(), sr_shape.size())};

            static constexpr const char* kInputNames[] = {"input", "state", "sr"};
            static constexpr const char* kOutputNames[] = {"output", "stateN"};
            auto outputs = ort_state_->vad_session->Run(
                Ort::RunOptions{nullptr},
                kInputNames, inputs.data(), inputs.size(),
                kOutputNames, 2);

            if (outputs.size() == 2) {
                const float prob = outputs[0].GetTensorData<float>()[0];
                const float* next_state = outputs[1].GetTensorData<float>();
                std::copy_n(next_state, ort_state_->vad_state.size(), ort_state_->vad_state.data());
                return prob;
            }
        } catch (...) {
            return 0.0f;
        }
    }
#endif
    // Fallback energy gate when ONNX model/runtime is not yet loaded: silent frames return 0.0f.
    double sum_sq = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        sum_sq += static_cast<double>(samples[i]) * static_cast<double>(samples[i]);
    }
    const double rms = std::sqrt(sum_sq / static_cast<double>(std::max<std::size_t>(count, 1)));
    return rms > 0.02 ? 0.85f : 0.0f;
}

std::string VadWakeword::evaluate_wakewords(const float* samples, std::size_t count) noexcept {
#if JARVIS_HAS_ONNXRUNTIME
    if (ort_state_ && !ort_state_->wakeword_sessions.empty()) {
        try {
            Ort::MemoryInfo mem_info = Ort::MemoryInfo::CreateCpu(
                OrtArenaAllocator, OrtMemTypeDefault);
            const std::array<std::int64_t, 2> input_shape{1, static_cast<std::int64_t>(count)};
            Ort::Value input_tensor = Ort::Value::CreateTensor<float>(
                mem_info, const_cast<float*>(samples), count, input_shape.data(), input_shape.size());

            static constexpr const char* kInputNames[] = {"input"};
            static constexpr const char* kOutputNames[] = {"output"};

            for (std::size_t i = 0; i < ort_state_->wakeword_sessions.size(); ++i) {
                auto& session = ort_state_->wakeword_sessions[i];
                const auto& spec = ort_state_->active_wakewords[i];
                auto outputs = session->Run(
                    Ort::RunOptions{nullptr},
                    kInputNames, &input_tensor, 1,
                    kOutputNames, 1);
                if (!outputs.empty()) {
                    const float score = outputs[0].GetTensorData<float>()[0];
                    if (score >= spec.threshold) {
                        return spec.id;
                    }
                }
            }
        } catch (...) {
            return {};
        }
    }
#else
    (void)samples;
    (void)count;
#endif
    return {};
}

VadRuntimeStatus VadWakeword::status() const noexcept {
    return VadRuntimeStatus{
        JARVIS_HAS_ONNXRUNTIME != 0,
        vad_model_loaded_.load(std::memory_order_acquire),
        wakeword_models_loaded_.load(std::memory_order_acquire),
        degraded_.load(std::memory_order_acquire),
    };
}

}  // namespace jarvis::audio
