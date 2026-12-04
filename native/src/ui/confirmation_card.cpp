#include "jarvis/ui/confirmation_card.hpp"

#include <QHBoxLayout>
#include <QVBoxLayout>

namespace jarvis::ui {

ConfirmationCard::ConfirmationCard(QWidget* parent) : QWidget(parent) {
    setObjectName(QStringLiteral("confirmationCard"));
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 12, 10);
    root->setSpacing(6);

    header_label_ = new QLabel(QStringLiteral("Tier-2 Action Confirmation"), this);
    command_label_ = new QLabel(this);
    command_label_->setWordWrap(true);

    auto* btn_row = new QHBoxLayout();
    approve_btn_ = new QPushButton(QStringLiteral("Approve"), this);
    reject_btn_ = new QPushButton(QStringLiteral("Reject"), this);
    btn_row->addStretch(1);
    btn_row->addWidget(reject_btn_);
    btn_row->addWidget(approve_btn_);

    root->addWidget(header_label_);
    root->addWidget(command_label_);
    root->addLayout(btn_row);

    connect(approve_btn_, &QPushButton::clicked, this, [this]() {
        if (!queue_.empty()) {
            const QString id = queue_.front().action_id;
            queue_.pop_front();
            display_front();
            Q_EMIT approved(id);
        }
    });
    connect(reject_btn_, &QPushButton::clicked, this, [this]() {
        if (!queue_.empty()) {
            const QString id = queue_.front().action_id;
            queue_.pop_front();
            display_front();
            Q_EMIT rejected(id);
        }
    });

    setVisible(false);
}

void ConfirmationCard::present_request(
    const QString& action_id,
    const QString& executable,
    const QStringList& argv,
    const QString& target_path) {
    queue_.push_back(PendingCardItem{action_id, executable, argv, target_path});
    if (queue_.size() == 1) {
        display_front();
    }
}

void ConfirmationCard::clear_request() {
    queue_.clear();
    display_front();
}

void ConfirmationCard::display_front() {
    if (queue_.empty()) {
        header_label_->setText(QStringLiteral("Tier-2 Action Confirmation"));
        command_label_->clear();
        setVisible(false);
        return;
    }

    const auto& item = queue_.front();
    QString cmd = item.argv.isEmpty()
        ? item.executable
        : QStringLiteral("%1 %2").arg(item.executable, item.argv.join(QLatin1Char(' ')));
    if (!item.target_path.isEmpty()) {
        cmd += QStringLiteral("\nTarget: %1").arg(item.target_path);
    }
    header_label_->setText(QStringLiteral("Tier-2 Confirmation Required (%1)").arg(item.action_id));
    command_label_->setText(cmd);
    setVisible(true);
}

}  // namespace jarvis::ui
