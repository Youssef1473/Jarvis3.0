#include "jarvis/ui/memory_editor_tab.hpp"

#include <QHBoxLayout>
#include <QLabel>
#include <QSplitter>
#include <QVBoxLayout>

namespace jarvis::ui {

MemoryEditorTab::MemoryEditorTab(QWidget* parent) : QWidget(parent) {
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 12, 12, 12);
    root->setSpacing(8);

    auto* splitter = new QSplitter(Qt::Horizontal, this);

    auto* left = new QWidget(splitter);
    auto* left_layout = new QVBoxLayout(left);
    left_layout->setContentsMargins(0, 0, 0, 0);
    left_layout->addWidget(new QLabel(QStringLiteral("user_profile.md"), left));
    profile_editor_ = new QPlainTextEdit(left);
    left_layout->addWidget(profile_editor_, 1);

    auto* right = new QWidget(splitter);
    auto* right_layout = new QVBoxLayout(right);
    right_layout->setContentsMargins(0, 0, 0, 0);
    right_layout->addWidget(new QLabel(QStringLiteral("Indexed Folders"), right));
    folders_list_ = new QListWidget(right);
    right_layout->addWidget(folders_list_, 1);

    splitter->addWidget(left);
    splitter->addWidget(right);
    splitter->setStretchFactor(0, 3);
    splitter->setStretchFactor(1, 1);

    auto* footer = new QHBoxLayout();
    save_btn_ = new QPushButton(QStringLiteral("Save Profile"), this);
    footer->addStretch(1);
    footer->addWidget(save_btn_);

    root->addWidget(splitter, 1);
    root->addLayout(footer);

    connect(save_btn_, &QPushButton::clicked, this, [this]() {
        Q_EMIT save_profile_requested(profile_editor_->toPlainText());
    });
}

void MemoryEditorTab::set_profile_text(const QString& markdown) {
    profile_editor_->setPlainText(markdown);
}

void MemoryEditorTab::set_indexed_folders(const QStringList& folders) {
    folders_list_->clear();
    folders_list_->addItems(folders);
}

}  // namespace jarvis::ui
