#include "jarvis/ipc/named_pipe_server.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace jarvis::ipc {
namespace {

constexpr ULONG_PTR kCtrlKey = 1;
constexpr ULONG_PTR kAudioKey = 2;
constexpr ULONG_PTR kShutdownKey = 99;
constexpr std::size_t kWriteQueueSlots = 16;

enum class ReadPhase : std::uint8_t {
    Connecting,
    ReadingHeader,
    ReadingPayload,
};

struct PreallocatedPacket {
    std::vector<std::uint8_t> data;
    std::size_t size{0};
};

}  // namespace

struct NamedPipeServer::IoContext {
    OVERLAPPED ov{};  // Must remain first field for LPOVERLAPPED -> IoContext* cast
    IoDirection dir{IoDirection::Read};
    PipeKind pipe{PipeKind::Ctrl};
    std::uint64_t generation{0};
    std::vector<std::uint8_t> buffer;
    std::size_t expected_bytes{0};
    std::size_t transferred_bytes{0};
    bool in_flight{false};
};

struct NamedPipeServer::PipeChannel {
    PipeKind kind{PipeKind::Ctrl};
    HANDLE handle{INVALID_HANDLE_VALUE};
    ReadPhase read_phase{ReadPhase::Connecting};
    std::atomic<bool> connected{false};
    std::uint64_t generation{1};
    bool read_in_flight{false};
    bool reconnect_pending{false};
    AudioFrameHeader pending_audio_header{};

    IoContext read_ctx{};
    IoContext write_ctx{};

    std::mutex write_mu;
    std::array<PreallocatedPacket, kWriteQueueSlots> write_queue{};
    std::size_t write_head{0};
    std::size_t write_tail{0};
    std::size_t write_count{0};
};

void resample_pcm_linear_mono(
    std::span<const std::int16_t> input,
    std::uint32_t src_rate,
    std::uint16_t channels,
    std::uint32_t dst_rate,
    std::vector<std::int16_t>& out_scratch) {
    out_scratch.clear();
    if (input.empty() || src_rate == 0 || dst_rate == 0 ||
        (channels != 1 && channels != 2) ||
        (input.size() % static_cast<std::size_t>(channels)) != 0) {
        return;
    }

    const std::size_t src_frames = input.size() / static_cast<std::size_t>(channels);
    if (src_rate == dst_rate && channels == 1) {
        out_scratch.assign(input.data(), input.data() + input.size());
        return;
    }

    const std::uint64_t numerator =
        static_cast<std::uint64_t>(src_frames) * static_cast<std::uint64_t>(dst_rate) +
        static_cast<std::uint64_t>(src_rate / 2U);
    std::size_t dst_frames =
        static_cast<std::size_t>(numerator / static_cast<std::uint64_t>(src_rate));
    if (dst_frames == 0) {
        dst_frames = 1;
    }

    auto read_mono_frame = [input, channels](std::size_t frame_idx) noexcept -> double {
        if (channels == 1) {
            return static_cast<double>(input[frame_idx]);
        }
        const std::size_t base = frame_idx * 2U;
        return 0.5 * (static_cast<double>(input[base]) + static_cast<double>(input[base + 1U]));
    };

    out_scratch.resize(dst_frames);
    if (src_frames == 1) {
        const long rounded = std::lround(read_mono_frame(0));
        const long clamped = std::clamp(rounded, -32768L, 32767L);
        std::fill(out_scratch.begin(), out_scratch.end(), static_cast<std::int16_t>(clamped));
        return;
    }

    const double ratio = static_cast<double>(src_rate) / static_cast<double>(dst_rate);
    const std::size_t max_src_idx = src_frames - 1U;
    const double max_src_pos = static_cast<double>(max_src_idx);
    for (std::size_t i = 0; i < dst_frames; ++i) {
        const double src_pos = std::min(static_cast<double>(i) * ratio, max_src_pos);
        const std::size_t idx0 = static_cast<std::size_t>(src_pos);
        const std::size_t idx1 = std::min(idx0 + 1U, max_src_idx);
        const double frac = src_pos - static_cast<double>(idx0);
        const double s0 = read_mono_frame(idx0);
        const double s1 = read_mono_frame(idx1);
        const double interp = s0 + frac * (s1 - s0);
        const long rounded = std::lround(interp);
        const long clamped = std::clamp(rounded, -32768L, 32767L);
        out_scratch[i] = static_cast<std::int16_t>(clamped);
    }
}

NamedPipeServer::NamedPipeServer(
    const std::atomic<std::uint64_t>& active_epoch,
    audio::SpscRingBuffer<std::int16_t>& playback_ring,
    CtrlMessageCallback on_ctrl_message,
    AudioArrivedCallback on_audio_arrived,
    std::uint32_t playback_sample_rate) noexcept
    : epoch_source_(&active_epoch),
      playback_ring_(playback_ring),
      on_ctrl_message_(std::move(on_ctrl_message)),
      on_audio_arrived_(std::move(on_audio_arrived)),
      playback_sample_rate_(playback_sample_rate == 0 ? 24000 : playback_sample_rate),
      ctrl_ch_(std::make_unique<PipeChannel>()),
      audio_ch_(std::make_unique<PipeChannel>()) {
    resample_scratch_.reserve(65536);
    constexpr std::size_t kCtrlBufBytes = sizeof(std::uint32_t) + kMaxCtrlPayloadBytes;
    constexpr std::size_t kAudioBufBytes = sizeof(AudioFrameHeader) + kMaxAudioPayloadBytes;

    ctrl_ch_->kind = PipeKind::Ctrl;
    ctrl_ch_->read_ctx.dir = IoDirection::Read;
    ctrl_ch_->read_ctx.pipe = PipeKind::Ctrl;
    ctrl_ch_->read_ctx.buffer.resize(kCtrlBufBytes);
    ctrl_ch_->write_ctx.dir = IoDirection::Write;
    ctrl_ch_->write_ctx.pipe = PipeKind::Ctrl;
    ctrl_ch_->write_ctx.buffer.resize(kCtrlBufBytes);
    for (auto& slot : ctrl_ch_->write_queue) {
        slot.data.resize(kCtrlBufBytes);
    }

    audio_ch_->kind = PipeKind::Audio;
    audio_ch_->read_ctx.dir = IoDirection::Read;
    audio_ch_->read_ctx.pipe = PipeKind::Audio;
    audio_ch_->read_ctx.buffer.resize(kAudioBufBytes);
    audio_ch_->write_ctx.dir = IoDirection::Write;
    audio_ch_->write_ctx.pipe = PipeKind::Audio;
    audio_ch_->write_ctx.buffer.resize(kAudioBufBytes);
    for (auto& slot : audio_ch_->write_queue) {
        slot.data.resize(kAudioBufBytes);
    }
}

NamedPipeServer::~NamedPipeServer() {
    stop();
}

bool NamedPipeServer::start() {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }

    iocp_ = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (iocp_ == nullptr) {
        return false;
    }

    if (!create_pipe_instance(*ctrl_ch_, kCtrlPipeName, kCtrlKey) ||
        !create_pipe_instance(*audio_ch_, kAudioPipeName, kAudioKey)) {
        stop();
        return false;
    }

    running_.store(true, std::memory_order_release);
    begin_connect(*ctrl_ch_);
    begin_connect(*audio_ch_);

    io_thread_ = std::jthread([this]() { iocp_thread_proc(); });
    return true;
}

void NamedPipeServer::stop() {
    running_.store(false, std::memory_order_release);
    if (iocp_ != nullptr) {
        ::PostQueuedCompletionStatus(iocp_, 0, kShutdownKey, nullptr);
    }
    if (io_thread_.joinable()) {
        io_thread_.join();
    }

    for (PipeChannel* ch : {ctrl_ch_.get(), audio_ch_.get()}) {
        if (ch != nullptr) {
            std::scoped_lock<std::mutex> lock(ch->write_mu);
            ch->connected.store(false, std::memory_order_release);
            ch->read_in_flight = false;
            ch->reconnect_pending = false;
            ch->write_ctx.in_flight = false;
            ch->write_head = 0;
            ch->write_tail = 0;
            ch->write_count = 0;
            if (ch->handle != INVALID_HANDLE_VALUE) {
                ::CancelIoEx(ch->handle, nullptr);
                ::CloseHandle(ch->handle);
                ch->handle = INVALID_HANDLE_VALUE;
            }
        }
    }

    if (iocp_ != nullptr) {
        ::CloseHandle(iocp_);
        iocp_ = nullptr;
    }
}

void NamedPipeServer::bind_epoch_source(
    const std::atomic<std::uint64_t>* epoch_source) noexcept {
    epoch_source_.store(
        epoch_source != nullptr ? epoch_source : &fallback_epoch_,
        std::memory_order_release);
}

std::uint64_t NamedPipeServer::current_epoch() const noexcept {
    const auto* src = epoch_source_.load(std::memory_order_acquire);
    return src != nullptr ? src->load(std::memory_order_acquire)
                          : fallback_epoch_.load(std::memory_order_acquire);
}

bool NamedPipeServer::create_pipe_instance(PipeChannel& ch, const wchar_t* name, ULONG_PTR key) {
    ch.handle = ::CreateNamedPipeW(
        name,
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1,
        65536,
        65536,
        0,
        nullptr);
    if (ch.handle == INVALID_HANDLE_VALUE) {
        return false;
    }
    return ::CreateIoCompletionPort(ch.handle, iocp_, key, 0) != nullptr;
}

void NamedPipeServer::begin_connect(PipeChannel& ch) {
    ch.read_phase = ReadPhase::Connecting;
    ch.connected.store(false, std::memory_order_release);

    for (int attempt = 0; attempt < 2; ++attempt) {
        ch.read_in_flight = true;
        ch.read_ctx.generation = ch.generation;
        std::memset(&ch.read_ctx.ov, 0, sizeof(OVERLAPPED));

        const BOOL ok = ::ConnectNamedPipe(ch.handle, &ch.read_ctx.ov);
        if (ok) {
            return;
        }

        const DWORD err = ::GetLastError();
        if (err == ERROR_IO_PENDING) {
            return;
        }
        if (err == ERROR_PIPE_CONNECTED) {
            const ULONG_PTR key = (ch.kind == PipeKind::Ctrl) ? kCtrlKey : kAudioKey;
            if (!::PostQueuedCompletionStatus(iocp_, 0, key, &ch.read_ctx.ov)) {
                ch.read_in_flight = false;
            }
            return;
        }

        ch.read_in_flight = false;
        if (err == ERROR_NO_DATA && attempt == 0) {
            ::DisconnectNamedPipe(ch.handle);
            continue;
        }
        return;
    }
}

bool NamedPipeServer::issue_read(PipeChannel& ch, std::uint8_t* dst, DWORD bytes) {
    ch.read_in_flight = true;
    ch.read_ctx.generation = ch.generation;
    std::memset(&ch.read_ctx.ov, 0, sizeof(OVERLAPPED));

    const BOOL ok = ::ReadFile(ch.handle, dst, bytes, nullptr, &ch.read_ctx.ov);
    if (!ok && ::GetLastError() != ERROR_IO_PENDING) {
        ch.read_in_flight = false;
        reconnect_pipe(ch);
        return false;
    }
    return true;
}

void NamedPipeServer::begin_read_header(PipeChannel& ch) {
    ch.read_phase = ReadPhase::ReadingHeader;
    ch.read_ctx.expected_bytes =
        (ch.kind == PipeKind::Ctrl) ? sizeof(std::uint32_t) : sizeof(AudioFrameHeader);
    ch.read_ctx.transferred_bytes = 0;
    (void)issue_read(ch, ch.read_ctx.buffer.data(), static_cast<DWORD>(ch.read_ctx.expected_bytes));
}

void NamedPipeServer::begin_read_payload(PipeChannel& ch, std::size_t bytes_needed) {
    if (bytes_needed > ch.read_ctx.buffer.size()) {
        reconnect_pipe(ch);
        return;
    }
    ch.read_phase = ReadPhase::ReadingPayload;
    ch.read_ctx.expected_bytes = bytes_needed;
    ch.read_ctx.transferred_bytes = 0;
    (void)issue_read(ch, ch.read_ctx.buffer.data(), static_cast<DWORD>(bytes_needed));
}

void NamedPipeServer::reconnect_pipe(PipeChannel& ch) {
    bool start_connect_now = false;
    {
        std::lock_guard<std::mutex> lock(ch.write_mu);
        if (!running_.load(std::memory_order_acquire) ||
            ch.handle == INVALID_HANDLE_VALUE ||
            ch.reconnect_pending) {
            return;
        }
        ch.connected.store(false, std::memory_order_release);
        ch.reconnect_pending = true;
        ++ch.generation;
        ch.write_head = 0;
        ch.write_tail = 0;
        ch.write_count = 0;
        start_connect_now = (!ch.read_in_flight && !ch.write_ctx.in_flight);
    }

    ::CancelIoEx(ch.handle, nullptr);
    ::DisconnectNamedPipe(ch.handle);

    if (start_connect_now) {
        {
            std::lock_guard<std::mutex> lock(ch.write_mu);
            ch.reconnect_pending = false;
        }
        begin_connect(ch);
    }
}

void NamedPipeServer::iocp_thread_proc() {
    while (true) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        LPOVERLAPPED ov = nullptr;

        const BOOL ok = ::GetQueuedCompletionStatus(iocp_, &bytes, &key, &ov, INFINITE);
        if (key == kShutdownKey) {
            break;
        }

        PipeChannel* ch = (key == kCtrlKey) ? ctrl_ch_.get()
                        : (key == kAudioKey) ? audio_ch_.get()
                                             : nullptr;
        if (ch == nullptr) {
            continue;
        }
        if (ov == nullptr) {
            reconnect_pipe(*ch);
            continue;
        }

        auto* ctx = reinterpret_cast<IoContext*>(ov);

        if (ctx->dir == IoDirection::Write) {
            bool should_begin_connect = false;
            bool call_reconnect = false;
            {
                std::lock_guard<std::mutex> lock(ch->write_mu);
                ch->write_ctx.in_flight = false;
                const bool is_stale = (ctx->generation != ch->generation);
                if (ch->reconnect_pending && !ch->read_in_flight && !ch->write_ctx.in_flight) {
                    ch->reconnect_pending = false;
                    should_begin_connect = true;
                } else if (!is_stale) {
                    if (!ok || !handle_write_completion_locked(*ch, bytes)) {
                        call_reconnect = true;
                    }
                }
            }
            if (should_begin_connect) {
                begin_connect(*ch);
            } else if (call_reconnect) {
                reconnect_pipe(*ch);
            }
            continue;
        }

        ch->read_in_flight = false;
        bool is_stale = false;
        bool should_begin_connect = false;
        {
            std::lock_guard<std::mutex> lock(ch->write_mu);
            is_stale = (ctx->generation != ch->generation);
            if (ch->reconnect_pending && !ch->read_in_flight && !ch->write_ctx.in_flight) {
                ch->reconnect_pending = false;
                should_begin_connect = true;
            }
        }

        if (should_begin_connect) {
            begin_connect(*ch);
            continue;
        }

        if (is_stale) {
            continue;
        }

        if (!ok) {
            reconnect_pipe(*ch);
            continue;
        }

        if (ch->read_phase == ReadPhase::Connecting) {
            ch->connected.store(true, std::memory_order_release);
            begin_read_header(*ch);
            continue;
        }

        if (bytes == 0) {
            reconnect_pipe(*ch);
            continue;
        }

        if (ch->kind == PipeKind::Ctrl) {
            handle_ctrl_read(*ch, bytes);
        } else {
            handle_audio_read(*ch, bytes);
        }
    }
}

void NamedPipeServer::handle_ctrl_read(PipeChannel& ch, DWORD bytes_transferred) {
    ch.read_ctx.transferred_bytes += bytes_transferred;
    if (ch.read_ctx.transferred_bytes < ch.read_ctx.expected_bytes) {
        const DWORD remaining =
            static_cast<DWORD>(ch.read_ctx.expected_bytes - ch.read_ctx.transferred_bytes);
        (void)issue_read(ch, ch.read_ctx.buffer.data() + ch.read_ctx.transferred_bytes, remaining);
        return;
    }

    if (ch.read_phase == ReadPhase::ReadingHeader) {
        std::uint32_t payload_len = 0;
        std::memcpy(&payload_len, ch.read_ctx.buffer.data(), sizeof(std::uint32_t));
        if (payload_len == 0 || payload_len > kMaxCtrlPayloadBytes) {
            reconnect_pipe(ch);
            return;
        }
        begin_read_payload(ch, payload_len);
        return;
    }

    const std::string_view json_view(
        reinterpret_cast<const char*>(ch.read_ctx.buffer.data()),
        ch.read_ctx.expected_bytes);

    auto doc = nlohmann::json::parse(json_view, nullptr, false);
    if (!doc.is_discarded() && doc.is_object()) {
        const std::string msg_type = doc.value("type", std::string{});
        if (is_system_scoped_message(msg_type)) {
            if (on_ctrl_message_) {
                on_ctrl_message_(json_view);
            }
        } else {
            // Turn-scoped messages must carry matching epoch_id.
            const bool has_epoch = doc.contains("epoch_id") && doc["epoch_id"].is_number_unsigned();
            const std::uint64_t msg_epoch = has_epoch ? doc["epoch_id"].get<std::uint64_t>() : 0;
            if (!has_epoch || msg_epoch != current_epoch()) {
                dropped_stale_ctrl_.fetch_add(1, std::memory_order_release);
            } else if (on_ctrl_message_) {
                on_ctrl_message_(json_view);
            }
        }
    }

    begin_read_header(ch);
}

void NamedPipeServer::handle_audio_read(PipeChannel& ch, DWORD bytes_transferred) {
    ch.read_ctx.transferred_bytes += bytes_transferred;
    if (ch.read_ctx.transferred_bytes < ch.read_ctx.expected_bytes) {
        const DWORD remaining =
            static_cast<DWORD>(ch.read_ctx.expected_bytes - ch.read_ctx.transferred_bytes);
        (void)issue_read(ch, ch.read_ctx.buffer.data() + ch.read_ctx.transferred_bytes, remaining);
        return;
    }

    if (ch.read_phase == ReadPhase::ReadingHeader) {
        std::memcpy(&ch.pending_audio_header, ch.read_ctx.buffer.data(), sizeof(AudioFrameHeader));
        if (ch.pending_audio_header.payload_bytes == 0 ||
            ch.pending_audio_header.payload_bytes > kMaxAudioPayloadBytes ||
            (ch.pending_audio_header.payload_bytes % sizeof(std::int16_t)) != 0) {
            reconnect_pipe(ch);
            return;
        }
        begin_read_payload(ch, ch.pending_audio_header.payload_bytes);
        return;
    }

    // Stale-Epoch Drop Law: O(1) discard without touching playback_ring_ or UI state.
    if (ch.pending_audio_header.epoch_id != current_epoch()) {
        dropped_stale_audio_.fetch_add(1, std::memory_order_release);
    } else {
        const std::size_t sample_count = ch.read_ctx.expected_bytes / sizeof(std::int16_t);
        const auto* samples = reinterpret_cast<const std::int16_t*>(ch.read_ctx.buffer.data());
        const std::span<const std::int16_t> pcm_span(samples, sample_count);
        const std::uint32_t src_rate = ch.pending_audio_header.sample_rate;
        const std::uint16_t channels = ch.pending_audio_header.channels;

        std::size_t pushed = 0;
        if (src_rate == playback_sample_rate_ && channels == 1) {
            pushed = playback_ring_.push_bulk(pcm_span);
        } else {
            resample_pcm_linear_mono(
                pcm_span,
                src_rate,
                channels,
                playback_sample_rate_,
                resample_scratch_);
            if (!resample_scratch_.empty()) {
                pushed = playback_ring_.push_bulk(
                    std::span<const std::int16_t>(resample_scratch_));
            }
        }

        if (pushed > 0 && on_audio_arrived_) {
            on_audio_arrived_();
        }
    }

    begin_read_header(ch);
}

bool NamedPipeServer::handle_write_completion_locked(PipeChannel& ch, DWORD bytes_transferred) {
    ch.write_ctx.transferred_bytes += bytes_transferred;
    if (ch.write_ctx.transferred_bytes < ch.write_ctx.expected_bytes) {
        ch.write_ctx.generation = ch.generation;
        ch.write_ctx.in_flight = true;
        std::memset(&ch.write_ctx.ov, 0, sizeof(OVERLAPPED));
        const DWORD remaining =
            static_cast<DWORD>(ch.write_ctx.expected_bytes - ch.write_ctx.transferred_bytes);
        if (!::WriteFile(
                ch.handle,
                ch.write_ctx.buffer.data() + ch.write_ctx.transferred_bytes,
                remaining,
                nullptr,
                &ch.write_ctx.ov) &&
            ::GetLastError() != ERROR_IO_PENDING) {
            ch.write_ctx.in_flight = false;
            return false;
        }
        return true;
    }

    return start_next_write_locked(ch);
}

bool NamedPipeServer::start_next_write_locked(PipeChannel& ch) {
    if (ch.write_ctx.in_flight || ch.write_count == 0 ||
        !ch.connected.load(std::memory_order_acquire) || ch.reconnect_pending) {
        return true;
    }

    PreallocatedPacket& front = ch.write_queue[ch.write_tail];
    std::memcpy(ch.write_ctx.buffer.data(), front.data.data(), front.size);
    ch.write_ctx.expected_bytes = front.size;
    ch.write_ctx.transferred_bytes = 0;
    ch.write_ctx.generation = ch.generation;
    ch.write_ctx.in_flight = true;

    ch.write_tail = (ch.write_tail + 1) % kWriteQueueSlots;
    --ch.write_count;

    std::memset(&ch.write_ctx.ov, 0, sizeof(OVERLAPPED));
    if (!::WriteFile(
            ch.handle,
            ch.write_ctx.buffer.data(),
            static_cast<DWORD>(ch.write_ctx.expected_bytes),
            nullptr,
            &ch.write_ctx.ov) &&
        ::GetLastError() != ERROR_IO_PENDING) {
        ch.write_ctx.in_flight = false;
        return false;
    }
    return true;
}

bool NamedPipeServer::enqueue_write(PipeChannel& ch, const std::uint8_t* data, std::size_t len) {
    if (!running_.load(std::memory_order_acquire) ||
        !ch.connected.load(std::memory_order_acquire) ||
        len == 0 ||
        len > ch.write_ctx.buffer.size()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(ch.write_mu);
    if (!running_.load(std::memory_order_acquire) ||
        !ch.connected.load(std::memory_order_acquire) ||
        ch.reconnect_pending ||
        ch.handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    if (!ch.write_ctx.in_flight && ch.write_count == 0) {
        std::memcpy(ch.write_ctx.buffer.data(), data, len);
        ch.write_ctx.expected_bytes = len;
        ch.write_ctx.transferred_bytes = 0;
        ch.write_ctx.generation = ch.generation;
        ch.write_ctx.in_flight = true;
        std::memset(&ch.write_ctx.ov, 0, sizeof(OVERLAPPED));

        if (!::WriteFile(
                ch.handle,
                ch.write_ctx.buffer.data(),
                static_cast<DWORD>(len),
                nullptr,
                &ch.write_ctx.ov) &&
            ::GetLastError() != ERROR_IO_PENDING) {
            ch.write_ctx.in_flight = false;
            ch.connected.store(false, std::memory_order_release);
            ++ch.generation;
            ch.write_head = 0;
            ch.write_tail = 0;
            ch.write_count = 0;
            if (running_.load(std::memory_order_acquire) && iocp_ != nullptr) {
                const ULONG_PTR key = (ch.kind == PipeKind::Ctrl) ? kCtrlKey : kAudioKey;
                ::PostQueuedCompletionStatus(iocp_, 0, key, nullptr);
            }
            return false;
        }
        return true;
    }

    if (ch.write_count >= kWriteQueueSlots) {
        dropped_write_frames_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    PreallocatedPacket& slot = ch.write_queue[ch.write_head];
    std::memcpy(slot.data.data(), data, len);
    slot.size = len;
    ch.write_head = (ch.write_head + 1) % kWriteQueueSlots;
    ++ch.write_count;
    return true;
}

bool NamedPipeServer::send_control(std::string_view json_utf8) {
    if (!is_ctrl_connected() || json_utf8.empty() || json_utf8.size() > kMaxCtrlPayloadBytes) {
        return false;
    }
    const std::uint32_t len = static_cast<std::uint32_t>(json_utf8.size());
    std::array<std::uint8_t, sizeof(std::uint32_t) + kMaxCtrlPayloadBytes> stack_buf{};
    std::memcpy(stack_buf.data(), &len, sizeof(std::uint32_t));
    std::memcpy(stack_buf.data() + sizeof(std::uint32_t), json_utf8.data(), len);
    return enqueue_write(*ctrl_ch_, stack_buf.data(), sizeof(std::uint32_t) + len);
}

bool NamedPipeServer::send_cancel(std::uint64_t epoch_id) {
    nlohmann::json msg{
        {"type", "cancel"},
        {"epoch_id", epoch_id},
    };
    return send_control(msg.dump());
}

bool NamedPipeServer::send_audio(
    std::uint64_t epoch_id,
    std::uint32_t sample_rate,
    std::uint16_t channels,
    std::span<const std::int16_t> pcm) {
    if (!is_audio_connected() || pcm.empty()) {
        return false;
    }
    const std::size_t byte_len = pcm.size() * sizeof(std::int16_t);
    if (byte_len > kMaxAudioPayloadBytes) {
        return false;
    }

    AudioFrameHeader hdr{};
    hdr.epoch_id = epoch_id;
    hdr.sample_rate = sample_rate;
    hdr.channels = channels;
    hdr.payload_bytes = static_cast<std::uint16_t>(byte_len);

    std::array<std::uint8_t, sizeof(AudioFrameHeader) + kMaxAudioPayloadBytes> stack_buf{};
    std::memcpy(stack_buf.data(), &hdr, sizeof(AudioFrameHeader));
    std::memcpy(stack_buf.data() + sizeof(AudioFrameHeader), pcm.data(), byte_len);
    return enqueue_write(*audio_ch_, stack_buf.data(), sizeof(AudioFrameHeader) + byte_len);
}

bool NamedPipeServer::is_ctrl_connected() const noexcept {
    return ctrl_ch_ && ctrl_ch_->connected.load(std::memory_order_acquire);
}

bool NamedPipeServer::is_audio_connected() const noexcept {
    return audio_ch_ && audio_ch_->connected.load(std::memory_order_acquire);
}

std::uint64_t NamedPipeServer::dropped_stale_ctrl() const noexcept {
    return dropped_stale_ctrl_.load(std::memory_order_acquire);
}

std::uint64_t NamedPipeServer::dropped_stale_audio() const noexcept {
    return dropped_stale_audio_.load(std::memory_order_acquire);
}

std::uint64_t NamedPipeServer::dropped_write_frames() const noexcept {
    return dropped_write_frames_.load(std::memory_order_acquire);
}

}  // namespace jarvis::ipc
