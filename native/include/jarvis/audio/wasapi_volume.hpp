#pragma once

#include <string>
#include <string_view>

namespace jarvis::audio {

struct VolumeResult {
    bool ok{false};
    std::string detail;
};

/// Controls the default Windows multimedia render endpoint via WASAPI IAudioEndpointVolume.
class WasapiVolume {
public:
    [[nodiscard]] static VolumeResult execute(
        std::string_view action,
        int level_percent = -1);
};

}  // namespace jarvis::audio
