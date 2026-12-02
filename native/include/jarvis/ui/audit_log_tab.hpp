#pragma once

#include <QLineEdit>
#include <QString>
#include <QTableWidget>
#include <QWidget>

namespace jarvis::ui {

/// Filterable table of executed/blocked OS actions.
class AuditLogTab final : public QWidget {
    Q_OBJECT

public:
    explicit AuditLogTab(QWidget* parent = nullptr);

public Q_SLOTS:
    void add_entry(
        const QString& timestamp,
        const QString& tier,
        const QString& executable,
        const QString& argv,
        const QString& outcome);

private Q_SLOTS:
    void apply_filter(const QString& query);

private:
    QLineEdit* filter_input_{nullptr};
    QTableWidget* table_{nullptr};
};

}  // namespace jarvis::ui
