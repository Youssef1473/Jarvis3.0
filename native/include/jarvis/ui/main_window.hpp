#pragma once

#include "jarvis/ui/audit_log_tab.hpp"
#include "jarvis/ui/confirmation_card.hpp"
#include "jarvis/ui/memory_editor_tab.hpp"
#include "jarvis/ui/transcript_panel.hpp"

#include <QCloseEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMainWindow>
#include <QPushButton>
#include <QString>
#include <QSystemTrayIcon>
#include <QTabWidget>

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace jarvis::ui {

/// Pure C++ Qt 6.12 Widgets companion shell with Minimize-to-Tray.
class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    [[nodiscard]] TranscriptPanel* transcript_panel() const noexcept { return transcript_panel_; }
    [[nodiscard]] ConfirmationCard* confirmation_card() const noexcept { return confirmation_card_; }
    [[nodiscard]] MemoryEditorTab* memory_editor_tab() const noexcept { return memory_editor_tab_; }
    [[nodiscard]] AuditLogTab* audit_log_tab() const noexcept { return audit_log_tab_; }
    [[nodiscard]] bool is_force_quit() const noexcept { return force_quit_; }

public Q_SLOTS:
    void set_connection_status(const QString& status_text);

Q_SIGNALS:
    void profile_saved(const QString& profile_path);
    void text_submitted(const QString& text);
    void ptt_triggered();

protected:
    void closeEvent(QCloseEvent* event) override;

private:
    void setup_tray_icon();
    void submit_current_prompt();
    void enqueue_profile_io(std::function<void()> task);
    void profile_io_loop();

    QTabWidget* tabs_{nullptr};
    TranscriptPanel* transcript_panel_{nullptr};
    ConfirmationCard* confirmation_card_{nullptr};
    MemoryEditorTab* memory_editor_tab_{nullptr};
    AuditLogTab* audit_log_tab_{nullptr};
    QLabel* status_label_{nullptr};
    QLineEdit* prompt_input_{nullptr};
    QPushButton* send_btn_{nullptr};
    QPushButton* ptt_btn_{nullptr};
    QSystemTrayIcon* tray_icon_{nullptr};
    bool force_quit_{false};

    std::mutex profile_io_mu_;
    std::condition_variable profile_io_cv_;
    std::deque<std::function<void()>> profile_io_queue_;
    bool stop_profile_io_{false};
    std::jthread profile_io_thread_;
};

}  // namespace jarvis::ui
