#pragma once

#include <cstdint>
#include <string_view>

namespace jarvis::ipc {

inline constexpr wchar_t kCtrlPipeName[] = L"\\\\.\\pipe\\jarvis_ctrl";
inline constexpr wchar_t kAudioPipeName[] = L"\\\\.\\pipe\\jarvis_audio";
inline constexpr std::uint32_t kMaxCtrlPayloadBytes = 65536;  // 64 KiB pre-allocated ctrl frame cap
inline constexpr std::uint16_t kMaxAudioPayloadBytes = 32768; // 32 KiB PCM payload cap

#pragma pack(push, 1)
struct AudioFrameHeader {
    std::uint64_t epoch_id{0};
    std::uint32_t sample_rate{16000};
    std::uint16_t channels{1};
    std::uint16_t payload_bytes{0};
};
#pragma pack(pop)

static_assert(sizeof(AudioFrameHeader) == 16, "AudioFrameHeader must be 16 bytes");

enum class ControlMessageType : std::uint16_t {
    Ping = 1,
    Cancel = 2,
    GpuStateUpdate = 3,
    ToolConfirmation = 4,
};

/// System-scoped messages are NEVER dropped by epoch_id.
[[nodiscard]] inline bool is_system_scoped_message(std::string_view type) noexcept {
    return type == "gpu_guard" ||
           type == "worker_ready" ||
           type == "profile_updated" ||
           type == "audit_event" ||
           type == "find_files_request" ||
           type == "find_files_result" ||
           type == "vision_request" ||
           type == "vision_result";
}

/// Turn-scoped messages MUST carry epoch_id and obey the O(1) Stale-Epoch Drop Law.
[[nodiscard]] inline bool is_turn_scoped_message(std::string_view type) noexcept {
    return type == "cancel" ||
           type == "speech_start" ||
           type == "speech_end" ||
           type == "text_query" ||
           type == "transcript" ||
           type == "tool_request" ||
           type == "tool_confirmation" ||
           type == "tool_result";
}

}  // namespace jarvis::ipc
