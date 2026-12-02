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
        if (!current_action_id_.isEmpty()) {
            const QString id = current_action_id_;
            clear_request();
            Q_EMIT approved(id);
        }
    });
    connect(reject_btn_, &QPushButton::clicked, this, [this]() {
        if (!current_action_id_.isEmpty()) {
            const QString id = current_action_id_;
            clear_request();
            Q_EMIT rejected(id);
        }
    });

    setVisible(false);
}

void ConfirmationCard::present_request(
    const QString& action_id,
    const QString& executable,
    const QStringList& argv) {
    current_action_id_ = action_id;
    const QString cmd = argv.isEmpty()
        ? executable
        : QStringLiteral("%1 %2").arg(executable, argv.join(QLatin1Char(' ')));
    header_label_->setText(QStringLiteral("Tier-2 Confirmation Required (%1)").arg(action_id));
    command_label_->setText(cmd);
    setVisible(true);
}

void ConfirmationCard::clear_request() {
    current_action_id_.clear();
    command_label_->clear();
    setVisible(false);
}

}  // namespace jarvis::ui
