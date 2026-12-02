#include "jarvis/audio/wasapi_render.hpp"

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <span>

namespace jarvis::audio {
namespace {

using Microsoft::WRL::ComPtr;

struct ScopedComInit {
    HRESULT hr{E_FAIL};
    ScopedComInit() noexcept {
        hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    }
    ~ScopedComInit() {
        if (SUCCEEDED(hr)) {
            ::CoUninitialize();
        }
    }
    [[nodiscard]] bool ok() const noexcept {
        return SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
    }
};

struct ScopedMmcss {
    HANDLE handle{nullptr};
    explicit ScopedMmcss(const wchar_t* task_name) noexcept {
        DWORD task_index = 0;
        handle = ::AvSetMmThreadCharacteristicsW(task_name, &task_index);
    }
    ~ScopedMmcss() {
        if (handle != nullptr) {
            ::AvRevertMmThreadCharacteristics(handle);
        }
    }
};

void close_event(HANDLE& h) noexcept {
    if (h != nullptr) {
        ::CloseHandle(h);
        h = nullptr;
    }
}

}  // namespace

WasapiRender::WasapiRender(
    SpscRingBuffer<std::int16_t>& input_ring,
    std::uint32_t sample_rate) noexcept
    : input_ring_(input_ring), sample_rate_(sample_rate) {}

WasapiRender::~WasapiRender() {
    stop();
}

bool WasapiRender::start() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wake_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    audio_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ready_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (stop_event_ == nullptr || wake_event_ == nullptr ||
        audio_event_ == nullptr || ready_event_ == nullptr) {
        close_event(stop_event_);
        close_event(wake_event_);
        close_event(audio_event_);
        close_event(ready_event_);
        return false;
    }

    has_audio_device_.store(false, std::memory_order_release);
    flush_requested_.store(false, std::memory_order_release);
    stream_paused_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    thread_ = std::jthread([this]() { render_thread_proc(); });
    return true;
}

void WasapiRender::stop() {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    has_audio_device_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    close_event(stop_event_);
    close_event(wake_event_);
    close_event(audio_event_);
    close_event(ready_event_);
}

bool WasapiRender::wait_until_ready(DWORD timeout_ms) const noexcept {
    if (ready_event_ == nullptr) {
        return false;
    }
    return ::WaitForSingleObject(ready_event_, timeout_ms) == WAIT_OBJECT_0;
}

void WasapiRender::flush_and_reset() noexcept {
    flush_requested_.store(true, std::memory_order_release);
    if (wake_event_ != nullptr) {
        ::SetEvent(wake_event_);
    }
}

void WasapiRender::notify_audio_ready() noexcept {
    if (wake_event_ != nullptr) {
        ::SetEvent(wake_event_);
    }
}

bool WasapiRender::is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

bool WasapiRender::has_audio_device() const noexcept {
    return has_audio_device_.load(std::memory_order_acquire);
}

bool WasapiRender::is_stream_paused() const noexcept {
    return stream_paused_.load(std::memory_order_acquire);
}

std::uint64_t WasapiRender::flush_count() const noexcept {
    return flush_count_.load(std::memory_order_acquire);
}

void WasapiRender::render_thread_proc() {
    ScopedComInit com;
    ScopedMmcss mmcss(L"Pro Audio");

    ComPtr<IAudioClient> audio_client;
    ComPtr<IAudioRenderClient> render_client;
    UINT32 buffer_frames = 0;
    bool has_audio_device = false;

    if (com.ok()) {
        ComPtr<IMMDeviceEnumerator> enumerator;
        ComPtr<IMMDevice> device;
        if (SUCCEEDED(::CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) &&
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) &&
            SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &audio_client))) {
            WAVEFORMATEX wfx{};
            wfx.wFormatTag = WAVE_FORMAT_PCM;
            wfx.nChannels = kChannels;
            wfx.nSamplesPerSec = sample_rate_;
            wfx.wBitsPerSample = 16;
            wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * (wfx.wBitsPerSample / 8));
            wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

            constexpr REFERENCE_TIME kBufferDuration = 200000;  // 20 ms
            constexpr DWORD kStreamFlags =
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

            if (SUCCEEDED(audio_client->Initialize(
                    AUDCLNT_SHAREMODE_SHARED, kStreamFlags, kBufferDuration, 0, &wfx, nullptr)) &&
                SUCCEEDED(audio_client->SetEventHandle(audio_event_)) &&
                SUCCEEDED(audio_client->GetBufferSize(&buffer_frames)) &&
                buffer_frames > 0 &&
                SUCCEEDED(audio_client->GetService(IID_PPV_ARGS(&render_client)))) {
                BYTE* init_data = nullptr;
                if (SUCCEEDED(render_client->GetBuffer(buffer_frames, &init_data))) {
                    (void)render_client->ReleaseBuffer(buffer_frames, AUDCLNT_BUFFERFLAGS_SILENT);
                }
                if (SUCCEEDED(audio_client->Start())) {
                    has_audio_device = true;
                }
            }
        }
    }

    has_audio_device_.store(has_audio_device, std::memory_order_release);
    if (ready_event_ != nullptr) {
        ::SetEvent(ready_event_);
    }

    const HANDLE wait_handles[3] = {stop_event_, wake_event_, audio_event_};
    const DWORD handle_count = has_audio_device ? 3 : 2;

    while (true) {
        const DWORD wait_res = ::WaitForMultipleObjects(handle_count, wait_handles, FALSE, INFINITE);
        if (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_FAILED) {
            break;
        }

        if (flush_requested_.exchange(false, std::memory_order_acq_rel)) {
            input_ring_.clear();
            if (has_audio_device) {
                (void)audio_client->Stop();
                (void)audio_client->Reset();
            }
            stream_paused_.store(true, std::memory_order_release);
            flush_count_.fetch_add(1, std::memory_order_release);
            continue;
        }

        if (stream_paused_.load(std::memory_order_acquire)) {
            if (input_ring_.empty()) {
                continue;
            }
            if (has_audio_device) {
                if (FAILED(audio_client->Start())) {
                    continue;
                }
            }
            stream_paused_.store(false, std::memory_order_release);
        }

        if (!has_audio_device) {
            continue;
        }

        UINT32 padding_frames = 0;
        if (FAILED(audio_client->GetCurrentPadding(&padding_frames))) {
            continue;
        }

        const UINT32 available_frames =
            buffer_frames > padding_frames ? (buffer_frames - padding_frames) : 0;
        if (available_frames == 0) {
            continue;
        }

        BYTE* data = nullptr;
        if (FAILED(render_client->GetBuffer(available_frames, &data)) || data == nullptr) {
            continue;
        }

        auto* out_samples = reinterpret_cast<std::int16_t*>(data);
        const std::size_t popped = input_ring_.pop_bulk(
            std::span<std::int16_t>(out_samples, available_frames));

        DWORD flags = 0;
        if (popped == 0) {
            flags = AUDCLNT_BUFFERFLAGS_SILENT;
        } else if (popped < available_frames) {
            std::fill(out_samples + popped, out_samples + available_frames, std::int16_t{0});
        }

        (void)render_client->ReleaseBuffer(available_frames, flags);
    }

    if (has_audio_device) {
        (void)audio_client->Stop();
    }
    running_.store(false, std::memory_order_release);
}

}  // namespace jarvis::audio
