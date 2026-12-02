#pragma once

#include <QLabel>
#include <QPushButton>
#include <QString>
#include <QStringList>
#include <QWidget>

namespace jarvis::ui {

/// Interactive Tier-2 approval card displaying exact executable + argv.
class ConfirmationCard final : public QWidget {
    Q_OBJECT

public:
    explicit ConfirmationCard(QWidget* parent = nullptr);

    void present_request(
        const QString& action_id,
        const QString& executable,
        const QStringList& argv);
    void clear_request();

Q_SIGNALS:
    void approved(const QString& action_id);
    void rejected(const QString& action_id);

private:
    QString current_action_id_;
    QLabel* header_label_{nullptr};
    QLabel* command_label_{nullptr};
    QPushButton* approve_btn_{nullptr};
    QPushButton* reject_btn_{nullptr};
};

}  // namespace jarvis::ui
