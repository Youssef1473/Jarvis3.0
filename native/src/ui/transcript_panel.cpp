#include "jarvis/ui/transcript_panel.hpp"

#include <QHBoxLayout>
#include <QVBoxLayout>

namespace jarvis::ui {

TranscriptPanel::TranscriptPanel(QWidget* parent) : QWidget(parent) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(8);

    auto* badge_row = new QHBoxLayout();
    state_badge_ = new QLabel(QStringLiteral("State: IDLE"), this);
    state_badge_->setObjectName(QStringLiteral("stateBadge"));
    gpu_badge_ = new QLabel(QStringLiteral("GPU: LOCAL_READY"), this);
    gpu_badge_->setObjectName(QStringLiteral("gpuBadge"));
    badge_row->addWidget(state_badge_);
    badge_row->addStretch(1);
    badge_row->addWidget(gpu_badge_);

    transcript_view_ = new QPlainTextEdit(this);
    transcript_view_->setReadOnly(true);
    transcript_view_->setPlaceholderText(QStringLiteral("Live transcript will appear here..."));

    root->addLayout(badge_row);
    root->addWidget(transcript_view_, 1);
}

void TranscriptPanel::append_message(const QString& speaker, const QString& text) {
    transcript_view_->appendPlainText(QStringLiteral("[%1] %2").arg(speaker, text));
}

void TranscriptPanel::set_assistant_state(const QString& state_text) {
    state_badge_->setText(QStringLiteral("State: %1").arg(state_text));
}

void TranscriptPanel::set_gpu_guard_mode(const QString& mode_text) {
    gpu_badge_->setText(QStringLiteral("GPU: %1").arg(mode_text));
}

}  // namespace jarvis::ui
