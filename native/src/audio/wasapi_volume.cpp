#include "jarvis/audio/wasapi_volume.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace jarvis::audio {
namespace {

using Microsoft::WRL::ComPtr;

struct ScopedComInit {
    HRESULT hr{E_FAIL};

    ScopedComInit() noexcept {
        hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    }

    ~ScopedComInit() {
        if (hr == S_OK || hr == S_FALSE) {
            ::CoUninitialize();
        }
    }

    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

    [[nodiscard]] bool ok() const noexcept {
        return hr == S_OK || hr == S_FALSE || hr == RPC_E_CHANGED_MODE;
    }
};

std::string format_hr(const char* prefix, HRESULT hr) {
    char buf[96]{};
    std::snprintf(buf, sizeof(buf), "%s (hr=0x%08lX)", prefix, static_cast<unsigned long>(hr));
    return std::string(buf);
}

}  // namespace

VolumeResult WasapiVolume::execute(std::string_view action, int level_percent) {
    if (action != "mute" && action != "unmute" && action != "up" && action != "down" &&
        action != "set") {
        return {false, "Unsupported volume action"};
    }

    ScopedComInit com;
    if (!com.ok()) {
        return {false, format_hr("CoInitializeEx failed", com.hr)};
    }

    ComPtr<IMMDeviceEnumerator> enumerator;
    HRESULT hr = ::CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        IID_PPV_ARGS(&enumerator));
    if (FAILED(hr) || !enumerator) {
        return {false, format_hr("CoCreateInstance(MMDeviceEnumerator) failed", hr)};
    }

    ComPtr<IMMDevice> device;
    hr = enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device);
    if (FAILED(hr) || !device) {
        return {false, format_hr("GetDefaultAudioEndpoint failed", hr)};
    }

    ComPtr<IAudioEndpointVolume> endpoint_vol;
    hr = device->Activate(
        __uuidof(IAudioEndpointVolume),
        CLSCTX_ALL,
        nullptr,
        reinterpret_cast<void**>(endpoint_vol.GetAddressOf()));
    if (FAILED(hr) || !endpoint_vol) {
        return {false, format_hr("Activate(IAudioEndpointVolume) failed", hr)};
    }

    if (action == "mute") {
        hr = endpoint_vol->SetMute(TRUE, nullptr);
        if (FAILED(hr)) {
            return {false, format_hr("SetMute(TRUE) failed", hr)};
        }
        return {true, "Audio muted"};
    }

    if (action == "unmute") {
        hr = endpoint_vol->SetMute(FALSE, nullptr);
        if (FAILED(hr)) {
            return {false, format_hr("SetMute(FALSE) failed", hr)};
        }
        return {true, "Audio unmuted"};
    }

    if (action == "up" || action == "down") {
        float current = 0.0f;
        hr = endpoint_vol->GetMasterVolumeLevelScalar(&current);
        if (FAILED(hr)) {
            return {false, format_hr("GetMasterVolumeLevelScalar failed", hr)};
        }
        const float target = (action == "up")
            ? std::min(1.0f, current + 0.10f)
            : std::max(0.0f, current - 0.10f);
        hr = endpoint_vol->SetMasterVolumeLevelScalar(target, nullptr);
        if (FAILED(hr)) {
            return {false, format_hr("SetMasterVolumeLevelScalar failed", hr)};
        }
        const int pct = static_cast<int>(std::lround(target * 100.0f));
        return {true, "Volume set to " + std::to_string(pct) + "%"};
    }

    // action == "set"
    if (level_percent < 0) {
        return {false, "Missing volume level percentage"};
    }
    const int clamped = std::clamp(level_percent, 0, 100);
    const float scalar = static_cast<float>(clamped) / 100.0f;
    hr = endpoint_vol->SetMasterVolumeLevelScalar(scalar, nullptr);
    if (FAILED(hr)) {
        return {false, format_hr("SetMasterVolumeLevelScalar failed", hr)};
    }
    return {true, "Volume set to " + std::to_string(clamped) + "%"};
}

}  // namespace jarvis::audio
