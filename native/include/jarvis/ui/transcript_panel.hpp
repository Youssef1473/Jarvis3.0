#pragma once

#include <QLabel>
#include <QPlainTextEdit>
#include <QString>
#include <QWidget>

namespace jarvis::ui {

/// Live conversation view + listening/thinking/speaking state & GPU Guard badges.
class TranscriptPanel final : public QWidget {
    Q_OBJECT

public:
    explicit TranscriptPanel(QWidget* parent = nullptr);

public Q_SLOTS:
    void append_message(const QString& speaker, const QString& text);
    void set_assistant_state(const QString& state_text);
    void set_gpu_guard_mode(const QString& mode_text);

private:
    QLabel* state_badge_{nullptr};
    QLabel* gpu_badge_{nullptr};
    QPlainTextEdit* transcript_view_{nullptr};
};

}  // namespace jarvis::ui
