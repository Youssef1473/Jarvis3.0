#include "jarvis/app_controller.hpp"
#include "jarvis/ui/main_window.hpp"

#include <QApplication>
#include <QFile>
#include <QStringList>
#include <QTimer>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);

    QFile qss(QStringLiteral(":/themes/dark.qss"));
    if (qss.open(QFile::ReadOnly | QFile::Text)) {
        app.setStyleSheet(QString::fromUtf8(qss.readAll()));
    }

    const bool smoke_test = app.arguments().contains(QStringLiteral("--smoke-test"));

    jarvis::AppController controller;
    if (!controller.initialize(smoke_test)) {
        return 1;
    }

    if (smoke_test) {
        controller.shutdown();
        return 0;
    }

    jarvis::ui::MainWindow window;
    controller.bind_ui(window);
    window.show();

#ifdef _WIN32
    // Trim one-time Qt/DLL startup init pages once initial paint settles.
    QTimer::singleShot(2000, &app, []() {
        (void)::SetProcessWorkingSetSize(
            ::GetCurrentProcess(),
            static_cast<SIZE_T>(-1),
            static_cast<SIZE_T>(-1));
    });
#endif

    const int exit_code = app.exec();
    controller.shutdown();
    return exit_code;
}
