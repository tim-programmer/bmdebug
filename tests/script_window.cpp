// A window for scripts to control, for script_test.py and script_board_test.py:
// script_window ELF HOST:PORT|cmsis-dap. Answers questions about the window on its input, and ends with that.
#include "app/log_panel.h"
#include "app/main_window.h"
#include "app/terminal_panel.h"

#include <QAction>
#include <QApplication>
#include <QDockWidget>
#include <QFileInfo>
#include <QLabel>
#include <QPlainTextEdit>
#include <QSettings>
#include <QStatusBar>
#include <QTemporaryDir>
#include <iostream>
#include <thread>

using State = probe::LiveSampler::State;

static QString answer(MainWindow &w, const std::string &question)
{
    const auto status = w.status();
    if (question == "script") {
        const auto *note = w.findChild<QLabel *>("scriptNote");
        return note && !note->isHidden() ? "yes" : "no";
    }
    if (question == "elf")
        return QFileInfo(w.programs().value(0)).fileName();
    if (question == "state")
        return QString(status.state == State::Running ? "running" : "not connected") + (status.core == probe::RunControl::State::Halted ? " halted" : " running");
    if (question == "plotted") {
        QStringList names;
        for (const auto &v : w.history().variables())
            names << QString::fromStdString(v.name);
        return names.join('|');
    }
    if (question == "samples")
        return QString::number(w.history().end());
    if (question == "terminal")
        return w.terminal()->output()->toPlainText().simplified();
    if (question == "forbid")
        return w.allowScripts(false) ? "on" : "off";
    if (question.starts_with("shot ")) {
        w.grab().save(QString::fromStdString(question.substr(5)));
        return "saved";
    }
    if (question == "events") { // shows or hides them
        auto *panel = w.findChild<QDockWidget *>("events");
        panel->setVisible(panel->isHidden());
        return panel->isHidden() ? "hidden" : "shown";
    }
    if (question == "source") {
        w.showSource(true);
        return "shown";
    }
    if (question.starts_with("serve ")) // for GDB, or another window
        return QString::number(w.serveGdb(true, uint16_t(std::stoi(question.substr(6)))));
    if (question == "start") {
        w.start();
        return "started";
    }
    if (question == "message")
        return w.statusBar()->currentMessage();
    if (question == "status") {
        const auto *l = w.findChild<QLabel *>("state");
        return l ? l->text() : QString();
    }
    return "?";
}

int main(int argc, char **argv)
{
    // Not the test mode of QStandardPaths: that would hide the CMSIS packs.
    const QTemporaryDir settings;
    QSettings::setPath(QSettings::NativeFormat, QSettings::UserScope, settings.path());
    QApplication app(argc, argv);
    QApplication::setOrganizationName("bmdebug-test");
    QApplication::setApplicationName("script-window");
    if (argc < 3)
        return 2;
    QSettings().clear();
    QSettings().setValue("whenHalted", "run"); // nobody is there to be asked
    MainWindow window;
    window.show();
    if (std::string(argv[2]) == "cmsis-dap")
        window.setEndpoint(probe::Endpoint::Kind::CmsisDap);
    else
        window.setEndpoint(probe::Endpoint::Kind::GdbServer, argv[2]);
    if (!window.openElf(argv[1], true))
        return 1;
    if (!window.allowScripts(true)) {
        std::cout << qPrintable(window.statusBar()->currentMessage()) << std::endl;
        return 1;
    }
    std::cout << "ready" << std::endl;
    std::thread reader([&] {
        for (std::string line; std::getline(std::cin, line);)
            QMetaObject::invokeMethod(&window, [&window, line] { std::cout << answer(window, line).toStdString() << std::endl; }, Qt::QueuedConnection);
        QMetaObject::invokeMethod(&app, &QCoreApplication::quit, Qt::QueuedConnection);
    });
    const int result = app.exec();
    reader.join();
    return result;
}
