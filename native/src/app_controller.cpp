#include "jarvis/app_controller.hpp"
#include "jarvis/audio/wasapi_volume.hpp"
#include "jarvis/system/app_paths.hpp"
#include "jarvis/ui/audit_log_tab.hpp"
#include "jarvis/ui/confirmation_card.hpp"
#include "jarvis/ui/main_window.hpp"
#include "jarvis/ui/transcript_panel.hpp"

#include <QDateTime>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace jarvis {
namespace {

std::wstring utf8_to_wide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int len = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(len), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    return out;
}

std::string wide_to_utf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int len = ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(len), '\0');
    ::WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len, nullptr, nullptr);
    return out;
}

QString tier_label(security::ActionTier tier) {
    switch (tier) {
        case security::ActionTier::Tier1Auto:
            return QStringLiteral("Tier 1");
        case security::ActionTier::Tier2Confirm:
            return QStringLiteral("Tier 2");
        case security::ActionTier::Tier3Deny:
        default:
            return QStringLiteral("Tier 3");
    }
}

security::ActionKind parse_action_kind(const std::string& kind_str) {
    if (kind_str == "launch_app") return security::ActionKind::LaunchGuiApp;
    if (kind_str == "close_app") return security::ActionKind::CloseApp;
    if (kind_str == "file_mutation") return security::ActionKind::FileMutation;
    if (kind_str == "read_only") return security::ActionKind::ReadOnlyQuery;
    if (kind_str == "volume_media") return security::ActionKind::VolumeMedia;
    return security::ActionKind::RunCliTool;
}

#pragma pack(push, 1)
struct BmpFileHeader {
    std::uint16_t type{0x4D42};  // "BM"
    std::uint32_t size{0};
    std::uint16_t reserved1{0};
    std::uint16_t reserved2{0};
    std::uint32_t off_bits{54};
};

struct BmpInfoHeader {
    std::uint32_t size{40};
    std::int32_t width{0};
    std::int32_t height{0};  // Negative => top-down DIB
    std::uint16_t planes{1};
    std::uint16_t bit_count{32};
    std::uint32_t compression{0};  // BI_RGB
    std::uint32_t size_image{0};
    std::int32_t x_pels_per_meter{0};
    std::int32_t y_pels_per_meter{0};
    std::uint32_t clr_used{0};
    std::uint32_t clr_important{0};
};
#pragma pack(pop)

static_assert(sizeof(BmpFileHeader) == 14, "BMP file header must be 14 bytes");
static_assert(sizeof(BmpInfoHeader) == 40, "BMP info header must be 40 bytes");

bool write_bgra_bmp(
    const std::filesystem::path& path,
    std::uint32_t width,
    std::uint32_t height,
    std::span<const std::uint8_t> bgra_pixels) {
    if (width == 0 || height == 0) {
        return false;
    }
    const std::size_t expected_bytes =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
    if (bgra_pixels.size() < expected_bytes || expected_bytes > 0xFFFFFFFFu - 54u) {
        return false;
    }

    BmpFileHeader fh{};
    fh.size = static_cast<std::uint32_t>(sizeof(BmpFileHeader) + sizeof(BmpInfoHeader) + expected_bytes);
    fh.off_bits = sizeof(BmpFileHeader) + sizeof(BmpInfoHeader);

    BmpInfoHeader ih{};
    ih.width = static_cast<std::int32_t>(width);
    ih.height = -static_cast<std::int32_t>(height);
    ih.size_image = static_cast<std::uint32_t>(expected_bytes);

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    out.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    out.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
    out.write(reinterpret_cast<const char*>(bgra_pixels.data()), static_cast<std::streamsize>(expected_bytes));
    out.flush();
    return out.good();
}

ipc::WorkerLaunchConfig make_worker_launch_config(const std::filesystem::path& root) {
    ipc::WorkerLaunchConfig cfg{};
    const auto venv_python = root / "brain" / ".venv" / "Scripts" / "python.exe";
    std::error_code ec;
    if (std::filesystem::exists(venv_python, ec)) {
        cfg.python_executable = venv_python;
    } else {
        cfg.python_executable = L"python.exe";
    }
    cfg.working_directory = root / "brain";
    cfg.module_name = L"jarvis_brain.main";
    return cfg;
}

}  // namespace

AppController::AppController(QObject* parent)
    : QObject(parent),
      wasapi_render_(playback_ring_),
      barge_in_(
          wasapi_render_,
          [this](std::uint64_t new_epoch) {
              cleanup_vision_bmps_except(new_epoch);
              (void)pipe_server_.send_cancel(new_epoch);
              vad_wakeword_.on_ptt_pressed();
          }),
      vad_wakeword_(
          capture_ring_,
          [this](audio::CaptureState state, const std::string& trigger_id) {
              const bool streaming = (state == audio::CaptureState::StreamingSpeech);
              Q_EMIT assistant_state_changed(
                  streaming ? QStringLiteral("LISTENING") : QStringLiteral("IDLE"));
              const std::uint64_t epoch = streaming
                  ? ((trigger_id == "ptt")
                         ? barge_in_.active_epoch()
                         : barge_in_.advance_epoch())
                  : barge_in_.active_epoch();
              if (streaming && trigger_id != "ptt") {
                  cleanup_vision_bmps_except(epoch);
              }
              if (streaming) {
                  nlohmann::json msg{
                      {"type", "speech_start"},
                      {"epoch_id", epoch},
                      {"trigger", trigger_id},
                  };
                  (void)pipe_server_.send_control(msg.dump());
              } else {
                  nlohmann::json msg{
                      {"type", "speech_end"},
                      {"epoch_id", epoch},
                      {"reason", trigger_id},
                      {"expected_bytes", vad_wakeword_.utterance_bytes()},
                  };
                  (void)pipe_server_.send_control(msg.dump());
              }
          },
          [this](const std::int16_t* samples, std::size_t count) {
              const std::uint64_t epoch = barge_in_.active_epoch();
              (void)pipe_server_.send_audio(
                  epoch,
                  audio::WasapiCapture::kSampleRate,
                  audio::WasapiCapture::kChannels,
                  std::span<const std::int16_t>(samples, count));
          }),
      wasapi_capture_(capture_ring_),
      pipe_server_(
          barge_in_.active_epoch_atomic(),
          playback_ring_,
          [this](std::string_view json_utf8) {
              std::string copy(json_utf8);
              enqueue_task([this, msg = std::move(copy)]() { handle_ctrl_json(msg); });
          },
          [this]() { wasapi_render_.notify_audio_ready(); }),
      worker_supervisor_(make_worker_launch_config(system::resolve_project_root())),
      gpu_guard_(
          [this](const std::string& json_utf8) {
              const auto doc = nlohmann::json::parse(json_utf8, nullptr, false);
              const std::string mode = doc.value("mode", std::string{"local_ready"});
              Q_EMIT gpu_guard_changed(
                  mode == "zero_vram" ? QStringLiteral("ZERO_VRAM_STANDBY")
                                      : QStringLiteral("LOCAL_READY"));
              (void)pipe_server_.send_control(json_utf8);
          },
          [this]() {
              cancel_vision_idle_timer();
              dxgi_capture_.release_device();
          }),
      process_watcher_(
          [this](bool started, std::wstring_view, std::uint32_t pid) {
              if (started) {
                  gpu_guard_.on_watchlist_process_started(pid);
              } else {
                  gpu_guard_.on_watchlist_process_exited(pid);
              }
          }),
      vram_monitor_(
          guard::VramMonitor::kDefaultThresholdMb,
          [this](std::uint64_t used_mb, bool over_threshold) {
              gpu_guard_.on_vram_sample(used_mb, over_threshold);
          }),
      policy_engine_(
          [this](const std::string& action_id, const security::ActionRequest& req) {
              QStringList args;
              args.reserve(static_cast<int>(req.argv.size()));
              for (const auto& a : req.argv) {
                  args.append(QString::fromStdString(a));
              }
              Q_EMIT confirmation_requested(
                  QString::fromStdString(action_id),
                  QString::fromStdString(req.executable),
                  args,
                  QString::fromStdString(req.target_path));
              const std::uint64_t conf_epoch =
                  (req.epoch_id != 0) ? req.epoch_id : barge_in_.active_epoch();
              nlohmann::json conf_msg{
                  {"type", "tool_confirmation"},
                  {"epoch_id", conf_epoch},
                  {"action_id", action_id},
                  {"executable", req.executable},
                  {"argv", req.argv},
              };
              emit_control_json(conf_msg.dump());
          },
          [this](const security::ActionRequest& req, const security::PolicyDecision& dec) {
              QStringList args;
              for (const auto& a : req.argv) {
                  args.append(QString::fromStdString(a));
              }
              Q_EMIT audit_event_logged(
                  QDateTime::currentDateTimeUtc().toString(Qt::ISODate),
                  tier_label(dec.tier),
                  QString::fromStdString(req.executable),
                  args.join(QLatin1Char(' ')),
                  QString::fromStdString(dec.reason));
          }),
      process_launcher_(job_sandbox_) {
    pipe_server_.bind_epoch_source(&barge_in_.active_epoch_atomic());
}

AppController::~AppController() {
    shutdown();
}

bool AppController::initialize(bool smoke_test) {
    if (initialized_) {
        return true;
    }

    const std::filesystem::path root = system::resolve_project_root();
    const std::filesystem::path config_dir = root / "config";
    std::error_code ec;
    if (std::filesystem::exists(config_dir / "allowlist.json", ec)) {
        (void)policy_engine_.load_allowlist(config_dir / "allowlist.json");
    }
    if (std::filesystem::exists(config_dir / "gpu_watchlist.json", ec)) {
        if (process_watcher_.load_watchlist(config_dir / "gpu_watchlist.json")) {
            const auto gg_cfg = process_watcher_.gpu_guard_config();
            vram_monitor_.set_threshold_mb(gg_cfg.vram_threshold_mb);
            gpu_guard_.set_cooldown_duration(std::chrono::seconds(gg_cfg.cooldown_seconds));
        }
    }
    if (std::filesystem::exists(config_dir / "privacy_blocklist.json", ec)) {
        (void)privacy_filter_.load_blocklist(config_dir / "privacy_blocklist.json");
    }
    if (std::filesystem::exists(config_dir / "wake_words.json", ec)) {
        (void)vad_wakeword_.load_config(config_dir / "wake_words.json");
    }

    if (!job_sandbox_.configure(512)) {
        return false;
    }

    if (smoke_test) {
        smoke_test_ = true;
        initialized_ = true;
        return true;
    }
    smoke_test_ = false;

    vision_stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    vision_idle_timer_ = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (vision_stop_event_ != nullptr && vision_idle_timer_ != nullptr) {
        vision_timer_thread_ = std::jthread([this]() { vision_timer_thread_proc(); });
    }

    stop_worker_ = false;
    task_worker_ = std::jthread([this]() { worker_loop(); });
    stop_tool_worker_ = false;
    tool_worker_ = std::jthread([this]() { tool_worker_loop(); });

    {
        std::lock_guard<std::mutex> lock(startup_state_mu_);
        startup_audit_backlog_.clear();
        startup_degraded_ = false;
        current_connection_status_ = QStringLiteral("Worker: Starting...");
    }

    bool degraded = false;
    const auto report_start_failure = [this, &degraded](const QString& component) {
        degraded = true;
        const QString ts = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        {
            std::lock_guard<std::mutex> lock(startup_state_mu_);
            startup_degraded_ = true;
            startup_audit_backlog_.push_back(StartupAuditEntry{
                ts,
                QStringLiteral("SYSTEM"),
                component,
                QString(),
                QStringLiteral("START_FAILED"),
            });
        }
        Q_EMIT audit_event_logged(
            ts,
            QStringLiteral("SYSTEM"),
            component,
            QString(),
            QStringLiteral("START_FAILED"));
    };

    if (!wasapi_render_.start()) {
        report_start_failure(QStringLiteral("wasapi_render"));
    }
    if (vad_wakeword_.start()) {
        wasapi_capture_.set_data_ready_event(vad_wakeword_.data_event_handle());
    } else {
        report_start_failure(QStringLiteral("vad_wakeword"));
    }
    if (!wasapi_capture_.start()) {
        report_start_failure(QStringLiteral("wasapi_capture"));
    }
    if (!barge_in_.start()) {
        report_start_failure(QStringLiteral("barge_in"));
    }
    if (!pipe_server_.start()) {
        report_start_failure(QStringLiteral("pipe_server"));
        std::lock_guard<std::mutex> lock(startup_state_mu_);
        current_connection_status_ = QStringLiteral("Worker: Degraded (startup failure)");
    }
    if (!process_watcher_.start()) {
        report_start_failure(QStringLiteral("process_watcher"));
    }
    const auto gg_cfg = process_watcher_.gpu_guard_config();
    const std::uint32_t vram_interval_ms = (gg_cfg.vram_poll_hz > 0.0)
        ? static_cast<std::uint32_t>(
              std::clamp(std::llround(1000.0 / gg_cfg.vram_poll_hz), 100LL, 60000LL))
        : guard::VramMonitor::kDefaultIntervalMs;
    if (!vram_monitor_.start(vram_interval_ms)) {
        report_start_failure(QStringLiteral("vram_monitor"));
    }
    const auto vad_status = vad_wakeword_.status();
    if (vad_status.degraded) {
        ::OutputDebugStringW(
            L"[Jarvis] WARNING: VadWakeword running in DEGRADED energy-gate mode "
            L"(ONNX Runtime or .onnx models unavailable).\n");
        const QString ts = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
        const QString reason = vad_status.onnx_compiled
            ? QStringLiteral("onnx_models_missing")
            : QStringLiteral("onnx_runtime_unavailable");
        {
            std::lock_guard<std::mutex> lock(startup_state_mu_);
            startup_audit_backlog_.push_back(StartupAuditEntry{
                ts,
                QStringLiteral("SYSTEM"),
                QStringLiteral("vad_wakeword"),
                reason,
                QStringLiteral("DEGRADED_ENERGY_GATE"),
            });
        }
        Q_EMIT audit_event_logged(
            ts,
            QStringLiteral("SYSTEM"),
            QStringLiteral("vad_wakeword"),
            reason,
            QStringLiteral("DEGRADED_ENERGY_GATE"));
    }
    if (!ollama_supervisor_.start()) {
        report_start_failure(QStringLiteral("ollama_supervisor"));
    }
    if (!worker_supervisor_.launch()) {
        report_start_failure(QStringLiteral("worker_supervisor"));
        std::lock_guard<std::mutex> lock(startup_state_mu_);
        current_connection_status_ = QStringLiteral("Worker: Degraded (startup failure)");
    }
    if (degraded) {
        Q_EMIT assistant_state_changed(QStringLiteral("DEGRADED"));
    }

    initialized_ = true;
    runtime_started_ = true;
    return true;
}

bool AppController::initialize_ipc_for_test() {
    if (initialized_) {
        return true;
    }
    if (!job_sandbox_.configure(512)) {
        return false;
    }
    stop_worker_ = false;
    task_worker_ = std::jthread([this]() { worker_loop(); });
    stop_tool_worker_ = false;
    tool_worker_ = std::jthread([this]() { tool_worker_loop(); });
    if (!pipe_server_.start()) {
        {
            std::lock_guard<std::mutex> lock(task_mu_);
            stop_worker_ = true;
        }
        task_cv_.notify_all();
        if (task_worker_.joinable()) {
            task_worker_.join();
        }
        {
            std::lock_guard<std::mutex> lock(tool_mu_);
            stop_tool_worker_ = true;
        }
        tool_cv_.notify_all();
        if (tool_worker_.joinable()) {
            tool_worker_.join();
        }
        return false;
    }
    smoke_test_ = false;
    initialized_ = true;
    ipc_test_started_ = true;
    return true;
}

void AppController::trigger_gpu_guard_process_for_test(std::uint32_t pid, bool started) {
    if (started) {
        gpu_guard_.on_watchlist_process_started(pid);
    } else {
        gpu_guard_.on_watchlist_process_exited(pid);
    }
}

void AppController::shutdown() {
    if (runtime_started_) {
        worker_supervisor_.shutdown();
        ollama_supervisor_.shutdown();
        vram_monitor_.stop();
        process_watcher_.stop();
        barge_in_.stop();
        wasapi_capture_.stop();
        vad_wakeword_.stop();
        wasapi_render_.stop();
    }

    {
        std::lock_guard<std::mutex> lock(task_mu_);
        stop_worker_ = true;
    }
    task_cv_.notify_all();
    if (task_worker_.joinable()) {
        task_worker_.join();
    }
    {
        std::lock_guard<std::mutex> lock(tool_mu_);
        stop_tool_worker_ = true;
    }
    tool_cv_.notify_all();
    if (tool_worker_.joinable()) {
        tool_worker_.join();
    }
    if (vision_stop_event_ != nullptr) {
        ::SetEvent(vision_stop_event_);
    }
    if (vision_timer_thread_.joinable()) {
        vision_timer_thread_.join();
    }
    if (vision_idle_timer_ != nullptr) {
        ::CloseHandle(vision_idle_timer_);
        vision_idle_timer_ = nullptr;
    }
    if (vision_stop_event_ != nullptr) {
        ::CloseHandle(vision_stop_event_);
        vision_stop_event_ = nullptr;
    }

    if (runtime_started_ || ipc_test_started_) {
        pipe_server_.stop();
        runtime_started_ = false;
        ipc_test_started_ = false;
    }

    dxgi_capture_.release_device();
    cleanup_all_vision_bmps();
    job_sandbox_.close();
    initialized_ = false;
}

void AppController::bind_ui(ui::MainWindow& window) {
    connect(this, &AppController::transcript_received,
            window.transcript_panel(), &ui::TranscriptPanel::append_message,
            Qt::QueuedConnection);
    connect(this, &AppController::assistant_state_changed,
            window.transcript_panel(), &ui::TranscriptPanel::set_assistant_state,
            Qt::QueuedConnection);
    connect(this, &AppController::gpu_guard_changed,
            window.transcript_panel(), &ui::TranscriptPanel::set_gpu_guard_mode,
            Qt::QueuedConnection);
    connect(this, &AppController::confirmation_requested,
            window.confirmation_card(), &ui::ConfirmationCard::present_request,
            Qt::QueuedConnection);
    connect(this, &AppController::audit_event_logged,
            window.audit_log_tab(), &ui::AuditLogTab::add_entry,
            Qt::QueuedConnection);
    connect(this, &AppController::connection_status_changed,
            &window, &ui::MainWindow::set_connection_status,
            Qt::QueuedConnection);

    connect(window.confirmation_card(), &ui::ConfirmationCard::approved,
            this, [this](const QString& action_id) {
                const std::string id = action_id.toStdString();
                enqueue_task([this, id]() { handle_confirmation_decision(id, true); });
            });
    connect(window.confirmation_card(), &ui::ConfirmationCard::rejected,
            this, [this](const QString& action_id) {
                const std::string id = action_id.toStdString();
                enqueue_task([this, id]() { handle_confirmation_decision(id, false); });
            });
    connect(&window, &ui::MainWindow::profile_saved,
            this, [this](const QString& profile_path) {
                const std::string path = profile_path.toStdString();
                enqueue_task([this, path]() {
                    nlohmann::json msg{
                        {"type", "profile_updated"},
                        {"path", path},
                    };
                    (void)pipe_server_.send_control(msg.dump());
                });
            });
    connect(&window, &ui::MainWindow::text_submitted,
            this, &AppController::submit_text_query);
    connect(&window, &ui::MainWindow::ptt_triggered,
            this, &AppController::trigger_ptt);

    std::vector<StartupAuditEntry> audit_backlog;
    bool startup_degraded = false;
    QString connection_status;
    {
        std::lock_guard<std::mutex> lock(startup_state_mu_);
        audit_backlog = std::move(startup_audit_backlog_);
        startup_audit_backlog_.clear();
        startup_degraded = startup_degraded_;
        connection_status = current_connection_status_;
    }

    for (const auto& entry : audit_backlog) {
        window.audit_log_tab()->add_entry(
            entry.ts, entry.tier, entry.exe, entry.argv, entry.outcome);
    }
    if (startup_degraded) {
        window.transcript_panel()->set_assistant_state(QStringLiteral("DEGRADED"));
    }
    if (!connection_status.isEmpty()) {
        window.set_connection_status(connection_status);
    }
}

void AppController::submit_text_query(const QString& text) {
    const QString trimmed = text.trimmed();
    if (trimmed.isEmpty()) {
        return;
    }

    const std::string utf8 = trimmed.toUtf8().toStdString();
    Q_EMIT transcript_received(QStringLiteral("You"), trimmed);
    Q_EMIT assistant_state_changed(QStringLiteral("THINKING"));

    enqueue_task([this, utf8]() {
        const std::uint64_t epoch = barge_in_.advance_epoch();
        cleanup_vision_bmps_except(epoch);
        wasapi_render_.flush_and_reset();

        nlohmann::json msg{
            {"type", "text_query"},
            {"epoch_id", epoch},
            {"text", utf8},
        };
        (void)pipe_server_.send_control(msg.dump());
    });
}

void AppController::trigger_ptt() {
    (void)barge_in_.trigger_barge_in();
}

std::uint64_t AppController::advance_epoch_for_test() noexcept {
    const std::uint64_t next = barge_in_.advance_epoch();
    cleanup_vision_bmps_except(next);
    return next;
}

void AppController::register_vision_bmp_for_test(
    std::uint64_t epoch_id,
    const std::filesystem::path& path) {
    track_vision_bmp(epoch_id, path);
}

void AppController::track_vision_bmp(
    std::uint64_t epoch_id,
    std::filesystem::path path) {
    std::lock_guard<std::mutex> lock(vision_bmps_mu_);
    pending_vision_bmps_.emplace_back(epoch_id, std::move(path));
}

void AppController::cleanup_vision_bmps_except(std::uint64_t active_epoch) noexcept {
    std::vector<std::filesystem::path> to_delete;
    {
        std::lock_guard<std::mutex> lock(vision_bmps_mu_);
        auto it = pending_vision_bmps_.begin();
        while (it != pending_vision_bmps_.end()) {
            if (it->first != active_epoch) {
                to_delete.push_back(std::move(it->second));
                it = pending_vision_bmps_.erase(it);
            } else {
                ++it;
            }
        }
    }
    std::error_code ec;
    for (const auto& p : to_delete) {
        std::filesystem::remove(p, ec);
    }
}

void AppController::cleanup_all_vision_bmps() noexcept {
    std::vector<std::filesystem::path> to_delete;
    {
        std::lock_guard<std::mutex> lock(vision_bmps_mu_);
        to_delete.reserve(pending_vision_bmps_.size());
        for (auto& entry : pending_vision_bmps_) {
            to_delete.push_back(std::move(entry.second));
        }
        pending_vision_bmps_.clear();
    }
    std::error_code ec;
    for (const auto& p : to_delete) {
        std::filesystem::remove(p, ec);
    }
}

void AppController::enqueue_task(std::function<void()> task) {
    if (smoke_test_) {
        if (task) {
            task();
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(task_mu_);
        if (stop_worker_ || !task_worker_.joinable()) {
            return;
        }
        if (task_queue_.size() >= 128) {
            task_queue_.pop_front();
        }
        task_queue_.push_back(std::move(task));
    }
    task_cv_.notify_one();
}

void AppController::worker_loop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(task_mu_);
            task_cv_.wait(lock, [this]() { return stop_worker_ || !task_queue_.empty(); });
            if (stop_worker_ && task_queue_.empty()) {
                return;
            }
            task = std::move(task_queue_.front());
            task_queue_.pop_front();
        }
        if (task) {
            task();
        }
    }
}

void AppController::enqueue_tool_task(std::function<void()> task) {
    if (smoke_test_) {
        if (task) {
            task();
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(tool_mu_);
        if (stop_tool_worker_ || !tool_worker_.joinable()) {
            return;
        }
        if (tool_queue_.size() >= 128) {
            tool_queue_.pop_front();
        }
        tool_queue_.push_back(std::move(task));
    }
    tool_cv_.notify_one();
}

void AppController::tool_worker_loop() {
    while (true) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(tool_mu_);
            tool_cv_.wait(lock, [this]() { return stop_tool_worker_ || !tool_queue_.empty(); });
            if (stop_tool_worker_ && tool_queue_.empty()) {
                return;
            }
            task = std::move(tool_queue_.front());
            tool_queue_.pop_front();
        }
        if (task) {
            task();
        }
    }
}

bool AppController::is_epoch_current(std::uint64_t epoch_id) const noexcept {
    if (smoke_test_) {
        return true;
    }
    return epoch_id == barge_in_.active_epoch();
}

void AppController::arm_vision_idle_timer() noexcept {
    if (vision_idle_timer_ == nullptr) {
        return;
    }
    LARGE_INTEGER due_time{};
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(kVisionIdleTimeout).count();
    due_time.QuadPart = -ms * 10000LL;  // relative time in 100-ns intervals
    (void)::SetWaitableTimer(vision_idle_timer_, &due_time, 0, nullptr, nullptr, FALSE);
}

void AppController::cancel_vision_idle_timer() noexcept {
    if (vision_idle_timer_ != nullptr) {
        (void)::CancelWaitableTimer(vision_idle_timer_);
    }
}

void AppController::vision_timer_thread_proc() {
    const HANDLE wait_handles[2] = {vision_stop_event_, vision_idle_timer_};
    while (true) {
        const DWORD wait_res = ::WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
        if (wait_res == WAIT_OBJECT_0 || wait_res == WAIT_FAILED) {
            break;
        }
        dxgi_capture_.release_device();
    }
}

void AppController::emit_control_json(const std::string& json_utf8) {
    (void)pipe_server_.send_control(json_utf8);
    Q_EMIT control_message_emitted(QString::fromStdString(json_utf8));
}

void AppController::handle_ctrl_json(const std::string& json_utf8) {
    const auto doc = nlohmann::json::parse(json_utf8, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return;
    }

    const std::string type = doc.value("type", std::string{});
    const std::uint64_t epoch_id = doc.value("epoch_id", std::uint64_t{0});

    if (type == "worker_ready") {
        const QString status = QStringLiteral("Worker: Connected");
        {
            std::lock_guard<std::mutex> lock(startup_state_mu_);
            current_connection_status_ = status;
        }
        Q_EMIT connection_status_changed(status);
        return;
    }

    if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
        return;
    }

    if (type == "transcript") {
        const std::string speaker = doc.value("speaker", std::string{"Jarvis"});
        const std::string text = doc.value("text", std::string{});
        Q_EMIT transcript_received(
            QString::fromStdString(speaker),
            QString::fromStdString(text));
        return;
    }

    if (type == "find_files_request") {
        const std::string query = doc.value("query", std::string{});
        const std::string req_id = doc.value("request_id", std::string{});
        enqueue_tool_task([this, query, req_id, epoch_id]() {
            if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
                cleanup_vision_bmps_except(barge_in_.active_epoch());
                return;
            }
            const auto results = everything_ipc_.find_files(utf8_to_wide(query));
            if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
                cleanup_vision_bmps_except(barge_in_.active_epoch());
                return;
            }
            nlohmann::json files = nlohmann::json::array();
            for (const auto& r : results) {
                files.push_back({
                    {"path", wide_to_utf8(r.full_path)},
                    {"is_folder", r.is_folder},
                });
            }
            nlohmann::json resp{
                {"type", "find_files_result"},
                {"request_id", req_id},
                {"files", std::move(files)},
            };
            if (epoch_id != 0) {
                resp["epoch_id"] = epoch_id;
            }
            (void)pipe_server_.send_control(resp.dump());
        });
        return;
    }

    if (type == "vision_request") {
        const std::string req_id = doc.value("request_id", std::string{});
        const std::string query = doc.value("query", std::string{});
        const bool capture_image = doc.value("capture_image", false);
        enqueue_tool_task([this, req_id, query, capture_image, epoch_id]() {
            if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
                cleanup_vision_bmps_except(barge_in_.active_epoch());
                return;
            }
            if (test_slow_tool_delay_.count() > 0) {
                std::unique_lock<std::mutex> lock(tool_mu_);
                tool_cv_.wait_for(lock, test_slow_tool_delay_, [this]() { return stop_tool_worker_; });
                if (stop_tool_worker_) {
                    return;
                }
            }
            // Runs strictly on tool_worker_ (non-GUI thread), safe for ScopedInputDesktop.
            const auto frame = dxgi_capture_.capture_frame(&privacy_filter_);
            if (dxgi_capture_.has_device()) {
                if (gpu_guard_.state() == guard::GpuGuardState::ZeroVramStandby) {
                    cancel_vision_idle_timer();
                    dxgi_capture_.release_device();
                } else {
                    arm_vision_idle_timer();
                }
            }
            if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
                cleanup_vision_bmps_except(barge_in_.active_epoch());
                return;
            }
            std::string image_path;
            if (capture_image && frame.ok && !frame.bgra_pixels.empty()) {
                std::error_code ec;
                const auto tmp_dir = std::filesystem::temp_directory_path(ec);
                if (!ec) {
                    const auto bmp_path = tmp_dir / ("jarvis_vision_" + std::to_string(epoch_id) + ".bmp");
                    if (write_bgra_bmp(bmp_path, frame.width, frame.height, frame.bgra_pixels)) {
                        track_vision_bmp(epoch_id, bmp_path);
                        image_path = wide_to_utf8(bmp_path.wstring());
                    }
                }
            }
            nlohmann::json resp{
                {"type", "vision_result"},
                {"epoch_id", epoch_id},
                {"request_id", req_id},
                {"query", query},
                {"ok", frame.ok},
                {"blocked_by_privacy", frame.blocked_by_privacy},
                {"ocr_text", std::string{}},
                {"image_path", image_path},
                {"width", frame.width},
                {"height", frame.height},
                {"error", frame.error},
            };
            if (frame.ok) {
                const auto ocr = winrt_ocr_.recognize_bgra(
                    frame.bgra_pixels, frame.width, frame.height);
                resp["ocr_ok"] = ocr.ok;
                resp["ocr_text"] = ocr.text;
                if (!ocr.ok && !ocr.error.empty()) {
                    resp["ocr_error"] = ocr.error;
                }
            }
            if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
                cleanup_vision_bmps_except(barge_in_.active_epoch());
                return;
            }
            (void)pipe_server_.send_control(resp.dump());
        });
        return;
    }

    if (type == "tool_request") {
        security::ActionRequest req{};
        req.kind = parse_action_kind(doc.value("kind", std::string{"run_cli"}));
        req.executable = doc.value("executable", std::string{});
        req.target_path = doc.value("target_path", std::string{});
        req.epoch_id = epoch_id;
        if (doc.contains("argv") && doc["argv"].is_array()) {
            for (const auto& item : doc["argv"]) {
                if (item.is_string()) {
                    req.argv.push_back(item.get<std::string>());
                }
            }
        }

        const auto decision = policy_engine_.evaluate(req);
        if (decision.tier == security::ActionTier::Tier1Auto) {
            enqueue_tool_task([this, req = std::move(req), epoch_id]() {
                execute_action_request(req, epoch_id);
            });
        } else if (decision.tier == security::ActionTier::Tier3Deny) {
            nlohmann::json resp{
                {"type", "tool_result"},
                {"epoch_id", epoch_id},
                {"executable", req.executable},
                {"status", "denied"},
                {"reason", decision.reason},
            };
            emit_control_json(resp.dump());
        }
    }
}

void AppController::handle_confirmation_decision(const std::string& action_id, bool approved) {
    const auto maybe_pending = policy_engine_.consume_pending_action(action_id, approved);
    const std::uint64_t epoch_id = (maybe_pending && maybe_pending->request.epoch_id != 0)
        ? maybe_pending->request.epoch_id
        : barge_in_.active_epoch();
    if (!maybe_pending.has_value()) {
        Q_EMIT audit_event_logged(
            QDateTime::currentDateTimeUtc().toString(Qt::ISODate),
            QStringLiteral("Tier 2"),
            QString::fromStdString(action_id),
            QString(),
            approved ? QStringLiteral("Expired/Unknown") : QStringLiteral("Rejected by user"));
        nlohmann::json resp{
            {"type", "tool_result"},
            {"epoch_id", epoch_id},
            {"action_id", action_id},
            {"status", "rejected"},
        };
        emit_control_json(resp.dump());
        return;
    }

    if (maybe_pending->request.kind == security::ActionKind::CloseApp) {
        enqueue_tool_task([this, pending = *maybe_pending, action_id, epoch_id]() {
            if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
                cleanup_vision_bmps_except(barge_in_.active_epoch());
                return;
            }
            bool terminated = false;
            for (const auto& pinned : pending.pinned_pids) {
                const std::wstring expected_exe = utf8_to_wide(
                    pinned.expected_exe_name.empty()
                        ? pending.request.executable
                        : pinned.expected_exe_name);
                if (process_launcher_.force_terminate_confirmed(
                        pinned.pid, pinned.creation_time, expected_exe)) {
                    terminated = true;
                }
            }
            Q_EMIT audit_event_logged(
                QDateTime::currentDateTimeUtc().toString(Qt::ISODate),
                QStringLiteral("Tier 2"),
                QString::fromStdString(pending.request.executable),
                QString::fromStdString(action_id),
                terminated ? QStringLiteral("Force-terminated pinned PID(s)")
                           : QStringLiteral("Pinned PID(s) exited or failed creation-time check"));
            if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
                cleanup_vision_bmps_except(barge_in_.active_epoch());
                return;
            }
            nlohmann::json resp{
                {"type", "tool_result"},
                {"epoch_id", epoch_id},
                {"action_id", action_id},
                {"kind", "close_app"},
                {"executable", pending.request.executable},
                {"status", terminated ? "closed" : "not_found"},
            };
            emit_control_json(resp.dump());
        });
        return;
    }

    enqueue_tool_task([this, req = maybe_pending->request, epoch_id]() {
        execute_action_request(req, epoch_id);
    });
}

void AppController::execute_action_request(
    const security::ActionRequest& req,
    std::uint64_t epoch_id) {
    if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
        return;
    }
    const auto emit_if_current = [this, epoch_id](const nlohmann::json& resp) {
        if (epoch_id != 0 && !is_epoch_current(epoch_id)) {
            return;
        }
        emit_control_json(resp.dump());
    };
    if (req.kind == security::ActionKind::VolumeMedia) {
        const std::string action = req.argv.empty() ? std::string{} : req.argv[0];
        int level_percent = -1;
        if (req.argv.size() >= 2) {
            int parsed = -1;
            const auto& level_str = req.argv[1];
            const auto [ptr, ec] = std::from_chars(
                level_str.data(), level_str.data() + level_str.size(), parsed);
            if (ec == std::errc{} && ptr == level_str.data() + level_str.size()) {
                level_percent = parsed;
            }
        }
        const auto vol_res = audio::WasapiVolume::execute(action, level_percent);
        nlohmann::json resp{
            {"type", "tool_result"},
            {"epoch_id", epoch_id},
            {"kind", "volume_media"},
            {"executable", req.executable.empty() ? std::string{"wasapi_volume"} : req.executable},
            {"status", vol_res.ok ? "executed" : "error"},
            {"detail", vol_res.detail},
        };
        emit_if_current(resp);
        return;
    }

    if (req.kind == security::ActionKind::FileMutation) {
        const std::string op = req.argv.empty() ? std::string{} : req.argv[0];
        const std::string target = !req.target_path.empty()
            ? req.target_path
            : (req.argv.size() >= 2 ? req.argv[1] : std::string{});
        bool ok = false;
        std::string detail;
        if (target.empty() ||
            policy_engine_.has_shell_metacharacters(target) ||
            policy_engine_.has_path_traversal(target) ||
            policy_engine_.is_protected_path(target, true)) {
            detail = "Invalid or protected target path";
        } else {
            const std::filesystem::path fs_path(utf8_to_wide(target));
            std::error_code ec;
            if (op == "mkdir") {
                ok = std::filesystem::create_directories(fs_path, ec) && !ec;
                if (!ok && !ec && std::filesystem::is_directory(fs_path, ec)) {
                    ok = true;
                }
                detail = ok ? ("Created directory " + target) : ("Failed to create directory: " + ec.message());
            } else if (op == "delete" || op == "remove") {
                ok = std::filesystem::remove(fs_path, ec) && !ec;
                detail = ok ? ("Removed " + target) : ("Failed to remove: " + ec.message());
            } else {
                detail = "Unsupported file mutation operation";
            }
        }
        nlohmann::json resp{
            {"type", "tool_result"},
            {"epoch_id", epoch_id},
            {"kind", "file_mutation"},
            {"executable", req.executable},
            {"status", ok ? "executed" : "error"},
            {"detail", detail},
        };
        emit_if_current(resp);
        return;
    }

    if (req.kind == security::ActionKind::CloseApp) {
        std::vector<security::LingeringProcess> lingering;
        const auto outcome = process_launcher_.close_app_by_name_or_escalate(
            utf8_to_wide(req.executable),
            security::ProcessLauncher::kGracefulCloseWaitMs,
            &lingering);
        if (outcome == security::CloseOutcome::EscalateTier2Confirm) {
            std::vector<security::PinnedPid> pinned;
            pinned.reserve(lingering.size());
            for (const auto& proc : lingering) {
                pinned.push_back(security::PinnedPid{
                    proc.pid,
                    proc.creation_time,
                    req.executable,
                });
            }
            security::ActionRequest esc_req = req;
            esc_req.epoch_id = epoch_id;
            const auto esc_decision =
                policy_engine_.issue_force_kill_confirmation(esc_req, std::move(pinned));
            if (esc_decision.tier == security::ActionTier::Tier3Deny) {
                nlohmann::json resp{
                    {"type", "tool_result"},
                    {"epoch_id", epoch_id},
                    {"kind", "close_app"},
                    {"executable", req.executable},
                    {"status", "denied"},
                    {"reason", esc_decision.reason},
                };
                emit_if_current(resp);
            }
            return;
        }
        nlohmann::json resp{
            {"type", "tool_result"},
            {"epoch_id", epoch_id},
            {"kind", "close_app"},
            {"executable", req.executable},
            {"status", outcome == security::CloseOutcome::ClosedCleanly ? "closed" : "not_found"},
        };
        emit_if_current(resp);
        return;
    }

    std::vector<std::wstring> wargs;
    wargs.reserve(req.argv.size());
    for (const auto& a : req.argv) {
        wargs.push_back(utf8_to_wide(a));
    }

    const bool wait_exit = (req.kind == security::ActionKind::RunCliTool);
    const auto launched = process_launcher_.launch(
        utf8_to_wide(req.executable), wargs, wait_exit);

    nlohmann::json resp{
        {"type", "tool_result"},
        {"epoch_id", epoch_id},
        {"executable", req.executable},
        {"status", launched.launched ? "executed" : "failed"},
        {"pid", launched.pid},
        {"exit_code", launched.exit_code},
    };
    emit_if_current(resp);
}

}  // namespace jarvis
