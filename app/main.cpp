#include "app/main_window.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QSettings>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("bmdebug"));
    QApplication::setOrganizationName(QStringLiteral("bmdebug"));
    QApplication::setDesktopFileName(QStringLiteral("bmdebug"));

    QCommandLineParser args;
    args.setApplicationDescription(QStringLiteral("Live plots of Cortex-M variables over CMSIS-DAP."));
    args.addHelpOption();
    args.addPositionalArgument(QStringLiteral("elf"), QStringLiteral("Firmware ELF, and those of any bootloaders, or a snapshot. Default: the last ones used."),
                               QStringLiteral("[elf...]"));
    args.process(app);

    MainWindow window;
    const QSettings settings;
    const QString last = settings.value(QStringLiteral("elf")).toString();
    const QStringList plotted = settings.value(QStringLiteral("plotted")).toStringList();
    window.show();
    const QString first = args.positionalArguments().value(0);
    if (probe::isCoreFile(first.toStdString())) {
        window.openSnapshot(first);
        return app.exec();
    }
    const bool opened = !args.positionalArguments().isEmpty() ? window.openElf(args.positionalArguments().first())
                                                              : !last.isEmpty() && window.openElf(last, true);
    for (const QString &other : args.positionalArguments().mid(1))
        window.addProgram(other);
    const QString stream = settings.value(QStringLiteral("stream")).toString();
    const QString format = settings.value(QStringLiteral("streamFormat")).toString();
    if (opened && !stream.isEmpty())
        window.setStream(stream, format);
    if (opened)
        for (const auto &name : plotted)
            window.setPlotted(name, true);
    return app.exec();
}
