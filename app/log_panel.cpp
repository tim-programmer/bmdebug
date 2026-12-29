#include "app/log_panel.h"
#include "probe/log.h"

#include <QClipboard>
#include <QFileDialog>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QScrollBar>
#include <QSysInfo>
#include <QVBoxLayout>

LogPanel::LogPanel(QWidget *parent) : QWidget(parent)
{
    m_output = new QPlainTextEdit;
    m_output->setObjectName(QStringLiteral("logText"));
    m_output->setReadOnly(true);
    m_output->setUndoRedoEnabled(false);
    m_output->setMaximumBlockCount(5000);
    m_output->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    auto *copy = new QPushButton(tr("Copy all"));
    copy->setObjectName(QStringLiteral("logCopy"));
    copy->setToolTip(tr("Copies the whole log, and the versions of bmdebug and the system. It has file names and the probe's serial number in it"));
    connect(copy, &QPushButton::clicked, this, [this] { QGuiApplication::clipboard()->setText(report()); });
    auto *saveButton = new QPushButton(tr("Save…"));
    connect(saveButton, &QPushButton::clicked, this, &LogPanel::save);
    auto *clear = new QPushButton(tr("Clear"));
    connect(clear, &QPushButton::clicked, m_output, &QPlainTextEdit::clear);

    auto *bar = new QHBoxLayout;
    bar->addWidget(copy);
    bar->addWidget(saveButton);
    bar->addStretch(1);
    bar->addWidget(clear);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addLayout(bar);
    layout->addWidget(m_output, 1);
}

void LogPanel::add(const QString &text, bool problem, const QDateTime &time)
{
    // Stay at the end, unless the user has scrolled up to read something.
    auto *bar = m_output->verticalScrollBar();
    const bool end = bar->value() == bar->maximum();
    const int before = bar->value();
    QString line = text.trimmed();
    line.replace(QLatin1Char('\n'), QStringLiteral("\n                "));
    if (problem && !line.startsWith(QStringLiteral("⚠")))
        line.prepend(QStringLiteral("⚠ "));
    m_output->appendPlainText(time.toString(QStringLiteral("HH:mm:ss.zzz")) + QStringLiteral("    ") + line);
    bar->setValue(end ? bar->maximum() : before);
}

void LogPanel::collect()
{
    for (const auto &e : probe::takeLog())
        add(QString::fromUtf8(e.text.c_str()), e.problem,
            QDateTime::fromMSecsSinceEpoch(std::chrono::duration_cast<std::chrono::milliseconds>(e.time.time_since_epoch()).count()));
}

QString LogPanel::version() { return QStringLiteral(BMDEBUG_VERSION); }

QString LogPanel::report() const
{
    return QStringLiteral("bmdebug %1 on %2 (%3), Qt %4, %5\n%6\n")
        .arg(version(), QSysInfo::prettyProductName(), QSysInfo::currentCpuArchitecture(), QString::fromLatin1(qVersion()),
             QDateTime::currentDateTime().toString(Qt::ISODate), m_output->toPlainText());
}

void LogPanel::save()
{
    const QString path = QFileDialog::getSaveFileName(this, tr("Save the log"), QStringLiteral("bmdebug-log.txt"), tr("Text (*.txt);;All files (*)"));
    if (path.isEmpty())
        return;
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text) || file.write(report().toUtf8()) < 0 || !file.commit())
        QMessageBox::warning(this, tr("Cannot save the log"), tr("Could not write %1: %2").arg(path, file.errorString()));
}
