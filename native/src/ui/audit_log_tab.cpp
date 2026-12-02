#include "jarvis/ui/audit_log_tab.hpp"

#include <QHeaderView>
#include <QVBoxLayout>

namespace jarvis::ui {

AuditLogTab::AuditLogTab(QWidget* parent) : QWidget(parent) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(8);

    filter_input_ = new QLineEdit(this);
    filter_input_->setPlaceholderText(QStringLiteral("Filter audit log (tier, executable, outcome)..."));

    table_ = new QTableWidget(0, 5, this);
    table_->setHorizontalHeaderLabels({
        QStringLiteral("Timestamp"),
        QStringLiteral("Tier"),
        QStringLiteral("Executable"),
        QStringLiteral("Arguments"),
        QStringLiteral("Outcome"),
    });
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);

    root->addWidget(filter_input_);
    root->addWidget(table_, 1);

    connect(filter_input_, &QLineEdit::textChanged, this, &AuditLogTab::apply_filter);
}

void AuditLogTab::add_entry(
    const QString& timestamp,
    const QString& tier,
    const QString& executable,
    const QString& argv,
    const QString& outcome) {
    const int row = table_->rowCount();
    table_->insertRow(row);
    table_->setItem(row, 0, new QTableWidgetItem(timestamp));
    table_->setItem(row, 1, new QTableWidgetItem(tier));
    table_->setItem(row, 2, new QTableWidgetItem(executable));
    table_->setItem(row, 3, new QTableWidgetItem(argv));
    table_->setItem(row, 4, new QTableWidgetItem(outcome));
}

void AuditLogTab::apply_filter(const QString& query) {
    const QString needle = query.trimmed();
    for (int row = 0; row < table_->rowCount(); ++row) {
        if (needle.isEmpty()) {
            table_->setRowHidden(row, false);
            continue;
        }
        bool match = false;
        for (int col = 0; col < table_->columnCount(); ++col) {
            const auto* item = table_->item(row, col);
            if (item != nullptr && item->text().contains(needle, Qt::CaseInsensitive)) {
                match = true;
                break;
            }
        }
        table_->setRowHidden(row, !match);
    }
}

}  // namespace jarvis::ui
