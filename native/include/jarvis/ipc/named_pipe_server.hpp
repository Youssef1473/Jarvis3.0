#pragma once

#include "jarvis/audio/spsc_ring_buffer.hpp"
#include "jarvis/ipc/protocol_types.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <thread>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jarvis::ipc {

/// Linearly resamples mono or interleaved stereo int16 PCM to mono at dst_rate.
/// Clears out_scratch and reuses its capacity for zero steady-state allocations.
void resample_pcm_linear_mono(
    std::span<const std::int16_t> input,
    std::uint32_t src_rate,
    std::uint16_t channels,
    std::uint32_t dst_rate,
    std::vector<std::int16_t>& out_scratch);

/// Overlapped Win32 IOCP server hosting \\.\pipe\jarvis_ctrl and \\.\pipe\jarvis_audio.
/// Uses pre-allocated reusable write buffers and tagged Read/Write IoContext structs.
/// Enforces the O(1) Stale-Epoch Drop Law on turn-scoped control messages and all audio frames.
class NamedPipeServer {
public:
    using CtrlMessageCallback = std::function<void(std::string_view json_utf8)>;
    using AudioArrivedCallback = std::function<void()>;

    NamedPipeServer(
        const std::atomic<std::uint64_t>& active_epoch,
        audio::SpscRingBuffer<std::int16_t>& playback_ring,
        CtrlMessageCallback on_ctrl_message = {},
        AudioArrivedCallback on_audio_arrived = {},
        std::uint32_t playback_sample_rate = 24000) noexcept;
    ~NamedPipeServer();

    NamedPipeServer(const NamedPipeServer&) = delete;
    NamedPipeServer& operator=(const NamedPipeServer&) = delete;

    [[nodiscard]] bool start();
    void stop();
    void bind_epoch_source(const std::atomic<std::uint64_t>* epoch_source) noexcept;
    [[nodiscard]] std::uint64_t current_epoch() const noexcept;

    [[nodiscard]] bool send_control(std::string_view json_utf8);
    [[nodiscard]] bool send_cancel(std::uint64_t epoch_id);
    [[nodiscard]] bool send_audio(
        std::uint64_t epoch_id,
        std::uint32_t sample_rate,
        std::uint16_t channels,
        std::span<const std::int16_t> pcm);

    [[nodiscard]] bool is_ctrl_connected() const noexcept;
    [[nodiscard]] bool is_audio_connected() const noexcept;
    [[nodiscard]] std::uint64_t dropped_stale_ctrl() const noexcept;
    [[nodiscard]] std::uint64_t dropped_stale_audio() const noexcept;
    [[nodiscard]] std::uint64_t dropped_write_frames() const noexcept;

private:
    enum class IoDirection : std::uint8_t { Read, Write };
    enum class PipeKind : std::uint8_t { Ctrl, Audio };
    struct IoContext;
    struct PipeChannel;

    void iocp_thread_proc();
    [[nodiscard]] bool create_pipe_instance(PipeChannel& ch, const wchar_t* name, ULONG_PTR key);
    void begin_connect(PipeChannel& ch);
    void begin_read_header(PipeChannel& ch);
    void begin_read_payload(PipeChannel& ch, std::size_t bytes_needed);
    [[nodiscard]] bool issue_read(PipeChannel& ch, std::uint8_t* dst, DWORD bytes);
    void handle_ctrl_read(PipeChannel& ch, DWORD bytes_transferred);
    void handle_audio_read(PipeChannel& ch, DWORD bytes_transferred);
    [[nodiscard]] bool handle_write_completion_locked(PipeChannel& ch, DWORD bytes_transferred);
    [[nodiscard]] bool start_next_write_locked(PipeChannel& ch);
    void reconnect_pipe(PipeChannel& ch);

    [[nodiscard]] bool enqueue_write(PipeChannel& ch, const std::uint8_t* data, std::size_t len);

    std::atomic<std::uint64_t> fallback_epoch_{1};
    std::atomic<const std::atomic<std::uint64_t>*> epoch_source_{&fallback_epoch_};
    audio::SpscRingBuffer<std::int16_t>& playback_ring_;
    CtrlMessageCallback on_ctrl_message_;
    AudioArrivedCallback on_audio_arrived_;
    std::uint32_t playback_sample_rate_{24000};
    std::vector<std::int16_t> resample_scratch_;

    HANDLE iocp_{nullptr};
    std::unique_ptr<PipeChannel> ctrl_ch_;
    std::unique_ptr<PipeChannel> audio_ch_;
    std::jthread io_thread_;
    std::atomic<bool> running_{false};
    std::atomic<std::uint64_t> dropped_stale_ctrl_{0};
    std::atomic<std::uint64_t> dropped_stale_audio_{0};
    std::atomic<std::uint64_t> dropped_write_frames_{0};
};

}  // namespace jarvis::ipc
