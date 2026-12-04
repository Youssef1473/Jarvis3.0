#include "jarvis/ui/confirmation_card.hpp"
#include "jarvis/ui/main_window.hpp"

#include <QApplication>
#include <QCloseEvent>
#include <QLabel>
#include <QPushButton>
#include <QStringList>
#include <QSystemTrayIcon>
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <vector>

namespace {

QApplication& ensure_qapp() {
    if (QApplication::instance() != nullptr) {
        return *qobject_cast<QApplication*>(QApplication::instance());
    }
    static int argc = 1;
    static char arg0[] = "phase5_ui_test";
    static char* argv[] = {arg0, nullptr};
    static QApplication app(argc, argv);
    return app;
}

QPushButton* find_button(jarvis::ui::ConfirmationCard& card, const QString& text) {
    const auto buttons = card.findChildren<QPushButton*>();
    for (QPushButton* btn : buttons) {
        if (btn->text() == text) {
            return btn;
        }
    }
    return nullptr;
}

QString combined_labels(const jarvis::ui::ConfirmationCard& card) {
    QString out;
    const auto labels = card.findChildren<QLabel*>();
    for (const QLabel* lbl : labels) {
        out += lbl->text() + QLatin1Char('\n');
    }
    return out;
}

}  // namespace

TEST_CASE("ConfirmationCard queues back-to-back requests in FIFO order", "[phase5][ui]") {
    ensure_qapp();

    jarvis::ui::ConfirmationCard card;
    std::vector<std::string> approved_ids;
    std::vector<std::string> rejected_ids;

    QObject::connect(&card, &jarvis::ui::ConfirmationCard::approved,
                     [&](const QString& id) { approved_ids.push_back(id.toStdString()); });
    QObject::connect(&card, &jarvis::ui::ConfirmationCard::rejected,
                     [&](const QString& id) { rejected_ids.push_back(id.toStdString()); });

    card.present_request(
        QStringLiteral("action_1"),
        QStringLiteral("git.exe"),
        QStringList{QStringLiteral("status")},
        QString{});
    card.present_request(
        QStringLiteral("action_2"),
        QStringLiteral("FileMutation"),
        QStringList{QStringLiteral("delete")},
        QStringLiteral("C:\\tmp\\foo.txt"));

    REQUIRE(card.isVisible());
    const QString initial_text = combined_labels(card);
    REQUIRE(initial_text.contains(QStringLiteral("action_1")));
    REQUIRE(initial_text.contains(QStringLiteral("git.exe status")));
    REQUIRE_FALSE(initial_text.contains(QStringLiteral("action_2")));

    QPushButton* approve_btn = find_button(card, QStringLiteral("Approve"));
    QPushButton* reject_btn = find_button(card, QStringLiteral("Reject"));
    REQUIRE(approve_btn != nullptr);
    REQUIRE(reject_btn != nullptr);

    approve_btn->click();
    REQUIRE(approved_ids == std::vector<std::string>{"action_1"});
    REQUIRE(card.isVisible());

    const QString second_text = combined_labels(card);
    REQUIRE(second_text.contains(QStringLiteral("action_2")));
    REQUIRE(second_text.contains(QStringLiteral("FileMutation delete")));
    REQUIRE(second_text.contains(QStringLiteral("C:\\tmp\\foo.txt")));

    reject_btn->click();
    REQUIRE(rejected_ids == std::vector<std::string>{"action_2"});
    REQUIRE_FALSE(card.isVisible());
}

TEST_CASE("MainWindow close hides to tray without setting force_quit", "[phase5][ui]") {
    ensure_qapp();

    jarvis::ui::MainWindow window;
    window.show();
    QApplication::processEvents();
    REQUIRE(window.isVisible());

    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        QCloseEvent close_ev;
        QApplication::sendEvent(&window, &close_ev);
        REQUIRE_FALSE(close_ev.isAccepted());
        REQUIRE_FALSE(window.isVisible());
        REQUIRE_FALSE(window.is_force_quit());
        const auto* tray = window.findChild<QSystemTrayIcon*>();
        REQUIRE(tray != nullptr);
        REQUIRE(tray->isVisible());
    } else {
        window.close();
        REQUIRE_FALSE(window.isVisible());
        REQUIRE_FALSE(window.is_force_quit());
    }
}
