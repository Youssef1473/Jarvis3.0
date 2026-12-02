#pragma once

#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QString>
#include <QWidget>

namespace jarvis::ui {

/// Live viewer/editor for data/user_profile.md & indexed folders.
class MemoryEditorTab final : public QWidget {
    Q_OBJECT

public:
    explicit MemoryEditorTab(QWidget* parent = nullptr);

    void set_profile_text(const QString& markdown);
    void set_indexed_folders(const QStringList& folders);

Q_SIGNALS:
    void save_profile_requested(const QString& markdown);

private:
    QPlainTextEdit* profile_editor_{nullptr};
    QListWidget* folders_list_{nullptr};
    QPushButton* save_btn_{nullptr};
};

}  // namespace jarvis::ui
