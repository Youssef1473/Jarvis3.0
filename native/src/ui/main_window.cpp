#include "jarvis/ui/main_window.hpp"
#include "jarvis/system/app_paths.hpp"

#include <QAction>
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QHBoxLayout>
#include <QMenu>
#include <QSaveFile>
#include <QStyle>
#include <QVBoxLayout>

namespace jarvis::ui {

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    setWindowTitle(QStringLiteral("Jarvis"));
    resize(960, 640);

    auto* central = new QWidget(this);
    auto* root = new QVBoxLayout(central);
    root->setContentsMargins(8, 8, 8, 8);
    root->setSpacing(8);

    confirmation_card_ = new ConfirmationCard(central);
    tabs_ = new QTabWidget(central);
    transcript_panel_ = new TranscriptPanel(tabs_);
    memory_editor_tab_ = new MemoryEditorTab(tabs_);
    audit_log_tab_ = new AuditLogTab(tabs_);

    tabs_->addTab(transcript_panel_, QStringLiteral("Transcript"));
    tabs_->addTab(memory_editor_tab_, QStringLiteral("Memory"));
    tabs_->addTab(audit_log_tab_, QStringLiteral("Audit Log"));

    auto* prompt_row = new QHBoxLayout();
    prompt_row->setSpacing(8);
    status_label_ = new QLabel(QStringLiteral("Worker: Starting..."), central);
    status_label_->setObjectName(QStringLiteral("statusBadge"));
    prompt_input_ = new QLineEdit(central);
    prompt_input_->setPlaceholderText(QStringLiteral("Type a command or question for Jarvis..."));
    send_btn_ = new QPushButton(QStringLiteral("Send"), central);
    ptt_btn_ = new QPushButton(QStringLiteral("PTT (Ctrl+Space)"), central);

    prompt_row->addWidget(status_label_);
    prompt_row->addWidget(prompt_input_, 1);
    prompt_row->addWidget(send_btn_);
    prompt_row->addWidget(ptt_btn_);

    root->addWidget(confirmation_card_);
    root->addWidget(tabs_, 1);
    root->addLayout(prompt_row);
    setCentralWidget(central);

    connect(prompt_input_, &QLineEdit::returnPressed,
            this, &MainWindow::submit_current_prompt);
    connect(send_btn_, &QPushButton::clicked,
            this, &MainWindow::submit_current_prompt);
    connect(ptt_btn_, &QPushButton::clicked,
            this, &MainWindow::ptt_triggered);

    const auto profile_fs = jarvis::system::resolve_project_root() / "data" / "user_profile.md";
    const QString profile_dir = QString::fromStdWString(profile_fs.parent_path().wstring());
    const QString profile_path = QString::fromStdWString(profile_fs.wstring());
    QFile profile_file(profile_path);
    if (profile_file.open(QFile::ReadOnly | QFile::Text)) {
        memory_editor_tab_->set_profile_text(QString::fromUtf8(profile_file.readAll()));
    }
    connect(memory_editor_tab_, &MemoryEditorTab::save_profile_requested, this,
            [this, profile_dir, profile_path](const QString& markdown) {
                QDir().mkpath(profile_dir);
                QSaveFile out(profile_path);
                if (out.open(QIODevice::WriteOnly | QIODevice::Text)) {
                    out.write(markdown.toUtf8());
                    if (out.commit()) {
                        Q_EMIT profile_saved(profile_path);
                    }
                }
            });

    setup_tray_icon();
}

void MainWindow::setup_tray_icon() {
    if (!QSystemTrayIcon::isSystemTrayAvailable()) {
        return;
    }

    tray_icon_ = new QSystemTrayIcon(
        style()->standardIcon(QStyle::SP_ComputerIcon), this);
    tray_icon_->setToolTip(QStringLiteral("Jarvis Assistant"));

    auto* menu = new QMenu(this);
    auto* show_action = menu->addAction(QStringLiteral("Show Jarvis"));
    auto* quit_action = menu->addAction(QStringLiteral("Quit"));

    connect(show_action, &QAction::triggered, this, [this]() {
        showNormal();
        raise();
        activateWindow();
    });
    connect(quit_action, &QAction::triggered, this, [this]() {
        force_quit_ = true;
        qApp->quit();
    });
    connect(tray_icon_, &QSystemTrayIcon::activated, this,
            [this](QSystemTrayIcon::ActivationReason reason) {
                if (reason == QSystemTrayIcon::Trigger ||
                    reason == QSystemTrayIcon::DoubleClick) {
                    showNormal();
                    raise();
                    activateWindow();
                }
            });

    tray_icon_->setContextMenu(menu);
    tray_icon_->show();
}

void MainWindow::set_connection_status(const QString& status_text) {
    if (status_label_ != nullptr) {
        status_label_->setText(status_text);
    }
}

void MainWindow::submit_current_prompt() {
    if (prompt_input_ == nullptr) {
        return;
    }
    const QString trimmed = prompt_input_->text().trimmed();
    if (trimmed.isEmpty()) {
        return;
    }
    prompt_input_->clear();
    Q_EMIT text_submitted(trimmed);
}

void MainWindow::closeEvent(QCloseEvent* event) {
    force_quit_ = true;
    if (tray_icon_ != nullptr) {
        tray_icon_->hide();
    }
    QMainWindow::closeEvent(event);
}

}  // namespace jarvis::ui
