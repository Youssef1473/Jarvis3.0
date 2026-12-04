#pragma once

#include "jarvis/audio/barge_in_controller.hpp"
#include "jarvis/audio/spsc_ring_buffer.hpp"
#include "jarvis/audio/vad_wakeword.hpp"
#include "jarvis/audio/wasapi_capture.hpp"
#include "jarvis/audio/wasapi_render.hpp"
#include "jarvis/guard/gpu_guard.hpp"
#include "jarvis/guard/process_watcher.hpp"
#include "jarvis/guard/vram_monitor.hpp"
#include "jarvis/ipc/named_pipe_server.hpp"
#include "jarvis/ipc/ollama_supervisor.hpp"
#include "jarvis/ipc/worker_supervisor.hpp"
#include "jarvis/security/job_sandbox.hpp"
#include "jarvis/security/policy_engine.hpp"
#include "jarvis/security/process_launcher.hpp"
#include "jarvis/system/everything_ipc.hpp"
#include "jarvis/vision/dxgi_capture.hpp"
#include "jarvis/vision/privacy_filter.hpp"
#include "jarvis/vision/winrt_ocr.hpp"

#include <QObject>
#include <QString>
#include <QStringList>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace jarvis::ui {
class MainWindow;
}  // namespace jarvis::ui

namespace jarvis {

/// Owns and connects all Process A subsystems off the Qt GUI thread,
/// marshaling UI updates to MainWindow exclusively via Qt::QueuedConnection.
class AppController final : public QObject {
    Q_OBJECT

public:
    explicit AppController(QObject* parent = nullptr);
    ~AppController() override;

    AppController(const AppController&) = delete;
    AppController& operator=(const AppController&) = delete;

    [[nodiscard]] bool initialize(bool smoke_test = false);
    [[nodiscard]] bool initialize_ipc_for_test();
    void shutdown();

    void bind_ui(ui::MainWindow& window);
    void submit_text_query(const QString& text);
    void trigger_ptt();
    void handle_ctrl_json(const std::string& json_utf8);
    void handle_confirmation_decision(const std::string& action_id, bool approved);

    void set_slow_tool_delay_for_test(std::chrono::milliseconds delay) noexcept {
        test_slow_tool_delay_ = delay;
    }
    void trigger_gpu_guard_process_for_test(std::uint32_t pid, bool started);
    [[nodiscard]] std::uint64_t advance_epoch_for_test() noexcept;
    void register_vision_bmp_for_test(
        std::uint64_t epoch_id,
        const std::filesystem::path& path);
    [[nodiscard]] std::uint64_t active_epoch() const noexcept {
        return barge_in_.active_epoch();
    }

    [[nodiscard]] bool is_initialized() const noexcept { return initialized_; }
    [[nodiscard]] security::PolicyEngine& policy_engine() noexcept { return policy_engine_; }
    [[nodiscard]] const security::PolicyEngine& policy_engine() const noexcept {
        return policy_engine_;
    }

Q_SIGNALS:
    void transcript_received(const QString& speaker, const QString& text);
    void assistant_state_changed(const QString& state_text);
    void gpu_guard_changed(const QString& mode_text);
    void connection_status_changed(const QString& status_text);
    void confirmation_requested(
        const QString& action_id,
        const QString& executable,
        const QStringList& argv,
        const QString& target_path = {});
    void audit_event_logged(
        const QString& timestamp,
        const QString& tier,
        const QString& executable,
        const QString& argv,
        const QString& outcome);
    void control_message_emitted(const QString& json_utf8);

private:
    struct StartupAuditEntry {
        QString ts;
        QString tier;
        QString exe;
        QString argv;
        QString outcome;
    };

    static constexpr std::chrono::seconds kVisionIdleTimeout{30};

    void enqueue_task(std::function<void()> task);
    void worker_loop();
    void enqueue_tool_task(std::function<void()> task);
    void tool_worker_loop();
    [[nodiscard]] bool is_epoch_current(std::uint64_t epoch_id) const noexcept;
    void arm_vision_idle_timer() noexcept;
    void cancel_vision_idle_timer() noexcept;
    void vision_timer_thread_proc();
    void track_vision_bmp(std::uint64_t epoch_id, std::filesystem::path path);
    void cleanup_vision_bmps_except(std::uint64_t active_epoch) noexcept;
    void cleanup_all_vision_bmps() noexcept;
    void emit_control_json(const std::string& json_utf8);
    void execute_action_request(
        const security::ActionRequest& req,
        std::uint64_t epoch_id);

    audio::SpscRingBuffer<std::int16_t> capture_ring_{16384};
    audio::SpscRingBuffer<std::int16_t> playback_ring_{4194304};

    audio::WasapiRender wasapi_render_;
    audio::BargeInController barge_in_;
    audio::VadWakeword vad_wakeword_;
    audio::WasapiCapture wasapi_capture_;

    ipc::NamedPipeServer pipe_server_;
    ipc::OllamaSupervisor ollama_supervisor_;
    ipc::WorkerSupervisor worker_supervisor_;

    guard::GpuGuard gpu_guard_;
    guard::ProcessWatcher process_watcher_;
    guard::VramMonitor vram_monitor_;

    security::JobSandbox job_sandbox_;
    security::PolicyEngine policy_engine_;
    security::ProcessLauncher process_launcher_;

    system::EverythingIpc everything_ipc_;
    vision::PrivacyFilter privacy_filter_;
    vision::DxgiCapture dxgi_capture_;
    vision::WinrtOcr winrt_ocr_;

    bool initialized_{false};
    bool runtime_started_{false};
    bool smoke_test_{false};
    bool ipc_test_started_{false};
    std::chrono::milliseconds test_slow_tool_delay_{0};

    std::mutex startup_state_mu_;
    std::vector<StartupAuditEntry> startup_audit_backlog_;
    bool startup_degraded_{false};
    QString current_connection_status_{QStringLiteral("Worker: Starting...")};

    std::mutex task_mu_;
    std::condition_variable task_cv_;
    std::deque<std::function<void()>> task_queue_;
    bool stop_worker_{false};
    std::jthread task_worker_;

    std::mutex tool_mu_;
    std::condition_variable tool_cv_;
    std::deque<std::function<void()>> tool_queue_;
    bool stop_tool_worker_{false};
    std::jthread tool_worker_;

    HANDLE vision_stop_event_{nullptr};
    HANDLE vision_idle_timer_{nullptr};
    std::jthread vision_timer_thread_;

    std::mutex vision_bmps_mu_;
    std::vector<std::pair<std::uint64_t, std::filesystem::path>> pending_vision_bmps_;
};

}  // namespace jarvis
