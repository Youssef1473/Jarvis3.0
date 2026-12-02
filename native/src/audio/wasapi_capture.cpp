#include "jarvis/audio/wasapi_capture.hpp"

#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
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

WasapiCapture::WasapiCapture(
    SpscRingBuffer<std::int16_t>& output_ring,
    HANDLE data_ready_event) noexcept
    : output_ring_(output_ring), data_ready_event_(data_ready_event) {}

void WasapiCapture::set_data_ready_event(HANDLE event) noexcept {
    data_ready_event_.store(event, std::memory_order_release);
}

WasapiCapture::~WasapiCapture() {
    stop();
}

bool WasapiCapture::start() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    audio_event_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (stop_event_ == nullptr || audio_event_ == nullptr) {
        close_event(stop_event_);
        close_event(audio_event_);
        return false;
    }

    running_.store(true, std::memory_order_release);
    thread_ = std::jthread([this]() { capture_thread_proc(); });
    return true;
}

void WasapiCapture::stop() {
    if (stop_event_ != nullptr) {
        ::SetEvent(stop_event_);
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    running_.store(false, std::memory_order_release);
    close_event(stop_event_);
    close_event(audio_event_);
}

bool WasapiCapture::is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
}

std::uint64_t WasapiCapture::dropped_samples() const noexcept {
    return dropped_samples_.load(std::memory_order_acquire);
}

void WasapiCapture::capture_thread_proc() {
    ScopedComInit com;
    if (!com.ok()) {
        running_.store(false, std::memory_order_release);
        return;
    }

    ScopedMmcss mmcss(L"Pro Audio");

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = ::CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator));
    if (FAILED(hr)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    ComPtr<IMMDevice> device;
    hr = enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &device);
    if (FAILED(hr)) {
        hr = enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &device);
    }
    if (FAILED(hr)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    ComPtr<IAudioClient> audio_client;
    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &audio_client);
    if (FAILED(hr)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = kChannels;
    wfx.nSamplesPerSec = kSampleRate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * (wfx.wBitsPerSample / 8));
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize = 0;

    constexpr REFERENCE_TIME kBufferDuration = 200000;  // 20 ms
    constexpr DWORD kStreamFlags =
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
        AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;

    hr = audio_client->Initialize(
        AUDCLNT_SHAREMODE_SHARED, kStreamFlags, kBufferDuration, 0, &wfx, nullptr);
    if (FAILED(hr)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    hr = audio_client->SetEventHandle(audio_event_);
    if (FAILED(hr)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    ComPtr<IAudioCaptureClient> capture_client;
    hr = audio_client->GetService(IID_PPV_ARGS(&capture_client));
    if (FAILED(hr)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    hr = audio_client->Start();
    if (FAILED(hr)) {
        running_.store(false, std::memory_order_release);
        return;
    }

    constexpr std::array<std::int16_t, 512> kZeroChunk{};
    const HANDLE wait_handles[2] = {stop_event_, audio_event_};

    while (true) {
        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_FAILED) {
            break;
        }

        UINT32 packet_frames = 0;
        while (SUCCEEDED(capture_client->GetNextPacketSize(&packet_frames)) && packet_frames > 0) {
            BYTE* data = nullptr;
            UINT32 num_frames = 0;
            DWORD flags = 0;
            hr = capture_client->GetBuffer(&data, &num_frames, &flags, nullptr, nullptr);
            if (FAILED(hr)) {
                break;
            }

            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || data == nullptr) {
                UINT32 remaining = num_frames;
                while (remaining > 0) {
                    const UINT32 chunk = std::min<UINT32>(
                        remaining, static_cast<UINT32>(kZeroChunk.size()));
                    const std::size_t pushed = output_ring_.push_bulk(
                        std::span<const std::int16_t>(kZeroChunk.data(), chunk));
                    if (pushed < chunk) {
                        dropped_samples_.fetch_add(chunk - pushed, std::memory_order_release);
                    }
                    remaining -= chunk;
                }
            } else {
                const auto* samples = reinterpret_cast<const std::int16_t*>(data);
                const std::size_t pushed = output_ring_.push_bulk(
                    std::span<const std::int16_t>(samples, num_frames));
                if (pushed < num_frames) {
                    dropped_samples_.fetch_add(num_frames - pushed, std::memory_order_release);
                }
            }

            if (HANDLE ev = data_ready_event_.load(std::memory_order_acquire); ev != nullptr) {
                ::SetEvent(ev);
            }

            (void)capture_client->ReleaseBuffer(num_frames);
        }
    }

    (void)audio_client->Stop();
    running_.store(false, std::memory_order_release);
}

}  // namespace jarvis::audio
