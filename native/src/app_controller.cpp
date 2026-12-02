#include "jarvis/app_controller.hpp"
#include "jarvis/audio/wasapi_volume.hpp"
#include "jarvis/system/app_paths.hpp"
#include "jarvis/ui/audit_log_tab.hpp"
#include "jarvis/ui/confirmation_card.hpp"
#include "jarvis/ui/main_window.hpp"
#include "jarvis/ui/transcript_panel.hpp"

#include <QDateTime>
#include <nlohmann/json.hpp>

#include <charconv>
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
              epoch_mirror_.store(new_epoch, std::memory_order_release);
              vad_wakeword_.on_ptt_pressed();
              Q_EMIT assistant_state_changed(QStringLiteral("LISTENING"));
              enqueue_task([this, new_epoch]() {
                  (void)pipe_server_.send_cancel(new_epoch);
              });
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
              if (streaming) {
                  epoch_mirror_.store(epoch, std::memory_order_release);
              }
              enqueue_task([this, streaming, epoch, trigger_id]() {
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
                      };
                      (void)pipe_server_.send_control(msg.dump());
                  }
              });
          },
          [this](const std::int16_t* samples, std::size_t count) {
              const std::uint64_t epoch = barge_in_.active_epoch();
              epoch_mirror_.store(epoch, std::memory_order_release);
              (void)pipe_server_.send_audio(
                  epoch,
                  audio::WasapiCapture::kSampleRate,
                  audio::WasapiCapture::kChannels,
                  std::span<const std::int16_t>(samples, count));
          }),
      wasapi_capture_(capture_ring_),
      pipe_server_(
          epoch_mirror_,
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
              enqueue_task([this, json_utf8]() {
                  (void)pipe_server_.send_control(json_utf8);
              });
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
                  args);
              const std::uint64_t conf_epoch =
                  (req.epoch_id != 0) ? req.epoch_id : barge_in_.active_epoch();
              nlohmann::json conf_msg{
                  {"type", "tool_confirmation"},
                  {"epoch_id", conf_epoch},
                  {"action_id", action_id},
                  {"executable", req.executable},
                  {"argv", req.argv},
              };
              (void)pipe_server_.send_control(conf_msg.dump());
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
      process_launcher_(job_sandbox_) {}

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
        (void)process_watcher_.load_watchlist(config_dir / "gpu_watchlist.json");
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
        initialized_ = true;
        return true;
    }

    vision_stop_event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    vision_idle_timer_ = ::CreateWaitableTimerW(nullptr, FALSE, nullptr);
    if (vision_stop_event_ != nullptr && vision_idle_timer_ != nullptr) {
        vision_timer_thread_ = std::jthread([this]() { vision_timer_thread_proc(); });
    }

    stop_worker_ = false;
    task_worker_ = std::jthread([this]() { worker_loop(); });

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
    if (!vram_monitor_.start()) {
        report_start_failure(QStringLiteral("vram_monitor"));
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
        pipe_server_.stop();
        runtime_started_ = false;
    }

    {
        std::lock_guard<std::mutex> lock(task_mu_);
        stop_worker_ = true;
    }
    task_cv_.notify_all();
    if (task_worker_.joinable()) {
        task_worker_.join();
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
    dxgi_capture_.release_device();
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
        epoch_mirror_.store(epoch, std::memory_order_release);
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

void AppController::enqueue_task(std::function<void()> task) {
    {
        std::lock_guard<std::mutex> lock(task_mu_);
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
        const auto results = everything_ipc_.find_files(utf8_to_wide(query));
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
        return;
    }

    if (type == "vision_request") {
        const std::string req_id = doc.value("request_id", std::string{});
        const std::string query = doc.value("query", std::string{});
        const bool capture_image = doc.value("capture_image", false);
        // Runs strictly on task_worker_ (non-GUI thread), safe for ScopedInputDesktop.
        const auto frame = dxgi_capture_.capture_frame(&privacy_filter_);
        if (dxgi_capture_.has_device()) {
            if (gpu_guard_.state() == guard::GpuGuardState::ZeroVramStandby) {
                cancel_vision_idle_timer();
                dxgi_capture_.release_device();
            } else {
                arm_vision_idle_timer();
            }
        }
        std::string image_path;
        if (capture_image && frame.ok && !frame.bgra_pixels.empty()) {
            std::error_code ec;
            const auto tmp_dir = std::filesystem::temp_directory_path(ec);
            if (!ec) {
                const auto bmp_path = tmp_dir / ("jarvis_vision_" + std::to_string(epoch_id) + ".bmp");
                if (write_bgra_bmp(bmp_path, frame.width, frame.height, frame.bgra_pixels)) {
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
        (void)pipe_server_.send_control(resp.dump());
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
            execute_action_request(req, epoch_id);
        } else if (decision.tier == security::ActionTier::Tier3Deny) {
            nlohmann::json resp{
                {"type", "tool_result"},
                {"epoch_id", epoch_id},
                {"executable", req.executable},
                {"status", "denied"},
                {"reason", decision.reason},
            };
            (void)pipe_server_.send_control(resp.dump());
        }
    }
}

void AppController::handle_confirmation_decision(const std::string& action_id, bool approved) {
    const auto maybe_req = policy_engine_.consume_confirmation(action_id, approved);
    const std::uint64_t epoch_id = (maybe_req && maybe_req->epoch_id != 0)
        ? maybe_req->epoch_id
        : barge_in_.active_epoch();
    if (!maybe_req.has_value()) {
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
        (void)pipe_server_.send_control(resp.dump());
        return;
    }

    if (maybe_req->kind == security::ActionKind::CloseApp) {
        const auto pids = process_launcher_.find_pids_by_name(utf8_to_wide(maybe_req->executable));
        bool terminated = false;
        for (DWORD pid : pids) {
            if (process_launcher_.force_terminate_confirmed(pid)) {
                terminated = true;
            }
        }
        nlohmann::json resp{
            {"type", "tool_result"},
            {"epoch_id", epoch_id},
            {"action_id", action_id},
            {"executable", maybe_req->executable},
            {"status", terminated ? "closed" : "not_found"},
        };
        (void)pipe_server_.send_control(resp.dump());
        return;
    }

    execute_action_request(*maybe_req, epoch_id);
}

void AppController::execute_action_request(
    const security::ActionRequest& req,
    std::uint64_t epoch_id) {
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
        (void)pipe_server_.send_control(resp.dump());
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
        (void)pipe_server_.send_control(resp.dump());
        return;
    }

    if (req.kind == security::ActionKind::CloseApp) {
        const auto outcome = process_launcher_.close_app_by_name_or_escalate(
            utf8_to_wide(req.executable));
        if (outcome == security::CloseOutcome::EscalateTier2Confirm) {
            (void)policy_engine_.evaluate(req);
            return;
        }
        nlohmann::json resp{
            {"type", "tool_result"},
            {"epoch_id", epoch_id},
            {"executable", req.executable},
            {"status", outcome == security::CloseOutcome::ClosedCleanly ? "closed" : "not_found"},
        };
        (void)pipe_server_.send_control(resp.dump());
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
    (void)pipe_server_.send_control(resp.dump());
}

}  // namespace jarvis
