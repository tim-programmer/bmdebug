// What to do next while the plot has no samples. These are the same actions
// as in the menus, also when the user has closed a dock or hidden a toolbar.
#include "app/main_window.h"
#include "app/plot_widget.h"

#include <QAction>
#include <QBoxLayout>
#include <QComboBox>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QFileInfo>
#include <QLabel>
#include <QMimeData>
#include <QToolButton>
#include <algorithm>

class PlotHint : public QWidget {
public:
    explicit PlotHint(QWidget *plot) : QWidget(plot)
    {
        setObjectName(QStringLiteral("plotHint"));
        auto *over = new QVBoxLayout(plot);
        over->setSizeConstraint(QLayout::SetNoConstraint); // keep room for side by side
        over->setContentsMargins(0, 0, 0, 0);
        over->addWidget(this);
        auto *column = new QVBoxLayout(this);
        column->addStretch();
        m_logo = new QLabel;
        m_logo->setPixmap(windowIcon().pixmap(64));
        column->addWidget(m_logo, 0, Qt::AlignCenter);
        m_title = new QLabel;
        m_title->setObjectName(QStringLiteral("plotTitle"));
        m_title->setTextFormat(Qt::PlainText);
        m_title->setForegroundRole(QPalette::Text);
        auto heading = font();
        heading.setBold(true);
        if (heading.pointSizeF() > 0)
            heading.setPointSizeF(heading.pointSizeF() * 1.4);
        m_title->setFont(heading);
        m_title->setAlignment(Qt::AlignCenter);
        m_title->setWordWrap(true);
        column->addWidget(m_title);
        m_note = new QLabel;
        m_note->setTextFormat(Qt::PlainText);
        m_note->setForegroundRole(QPalette::Text);
        m_note->setAlignment(Qt::AlignCenter);
        m_note->setWordWrap(true);
        m_note->setTextInteractionFlags(Qt::TextSelectableByMouse);
        column->addWidget(m_note);
        column->addSpacing(fontMetrics().height() / 2);
        m_row = new QHBoxLayout;
        m_row->setAlignment(Qt::AlignCenter);
        column->addLayout(m_row);
        column->addStretch();
    }

    QToolButton *button(QAction *action)
    {
        auto *b = new QToolButton;
        b->setDefaultAction(action);
        b->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        b->setFocusPolicy(Qt::StrongFocus);
        m_row->addWidget(b, 0, Qt::AlignCenter);
        return b;
    }

    void message(const QString &title, const QString &note, std::initializer_list<QToolButton *> buttons = {})
    {
        m_title->setText(title);
        m_note->setText(note);
        m_note->setVisible(!note.isEmpty());
        for (int i = 0; i < m_row->count(); ++i) {
            auto *b = m_row->itemAt(i)->widget();
            b->setVisible(std::find(buttons.begin(), buttons.end(), b) != buttons.end());
        }
        arrange();
        show();
    }

    QToolButton *open, *project, *snapshot, *find, *run, *log;

protected:
    void resizeEvent(QResizeEvent *) override { arrange(); }

private:
    void arrange()
    {
        const bool welcome = !project->isHidden();
        const int needed = open->sizeHint().width() + project->sizeHint().width() + snapshot->sizeHint().width() + 2 * m_row->spacing();
        const bool stack = welcome && width() < needed + 24;
        m_row->setDirection(stack ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
        m_logo->setVisible(welcome && height() > fontMetrics().height() * (stack ? 17 : 13) && !m_logo->pixmap().isNull());
    }

    QLabel *m_logo, *m_title, *m_note;
    QBoxLayout *m_row;
};

void MainWindow::setUpPlotHint(QAction *open, QAction *project, QAction *snapshot, QAction *find)
{
    auto *hint = m_plotHint = new PlotHint(m_plot);
    hint->open = hint->button(open);
    hint->project = hint->button(project);
    hint->snapshot = hint->button(snapshot);
    hint->find = hint->button(find);
    hint->run = hint->button(m_run);
    auto *log = new QAction(tr("Show log"), this);
    connect(log, &QAction::triggered, this, [this] {
        m_logDock->show();
        m_logDock->raise();
    });
    hint->log = hint->button(log);
}

void MainWindow::showPlotHint(const probe::LiveSampler::Status &status, bool recorded)
{
    using State = probe::LiveSampler::State;
    using Core = probe::RunControl::State;
    auto *hint = m_plotHint;
    if (!hint)
        return;
    hint->find->defaultAction()->setEnabled(!m_elfPath.isEmpty());
    if (recorded)
        return hint->hide();
    if (m_elfPath.isEmpty())
        return hint->message(tr("Open a file to get started"), tr("Drop a firmware ELF, project or snapshot here, or choose one below."),
                             {hint->open, hint->project, hint->snapshot});
    if (m_programming)
        return hint->message(tr("Programming the target…"), {});
    if (status.state == State::Connecting)
        return hint->message(tr("Connecting…"), {});
    if (status.state == State::Failed)
        return hint->message(tr("Connection failed"), status.stuck ? m_state->text() : QString::fromStdString(status.error), {hint->run, hint->log});
    if (status.recorded)
        return hint->message(tr("No samples to show"), tr("This snapshot has no data for the current plot. Inspect saved values in Variables."), {hint->find});
    if (status.state == State::Running && !status.liveReads)
        return hint->message(tr("Live plotting unavailable"), tr("This GDB server cannot read memory while the core runs."));
    if (m_selected.empty() && m_traced.empty() && m_stream->currentIndex() <= 0 && m_taskHistory.variables().empty()) {
        if (shown().variables.empty())
            return hint->message(tr("No variables found"), tr("Open an ELF with debug information to see global and static variables."), {hint->open});
        return hint->message(tr("Choose variables to plot"), tr("Tick a variable or enter an expression in the Variables panel."), {hint->find});
    }
    if (!m_selected.empty() && !m_traffic->on(TrafficPanel::Plot))
        return hint->message(tr("Plot sampling is off"), tr("Open Bandwidth (Alt+8) and tick Plotted variables to enable sampling."));
    if (m_stream->currentIndex() > 0 && !m_traffic->on(TrafficPanel::Stream))
        return hint->message(tr("Stream sampling is off"), tr("Open Bandwidth (Alt+8) and tick Stream to enable sampling."));
    if (status.state == State::Stopped)
        return hint->message(tr("Ready to plot"), tr("Check your connection settings, then press F5 to start sampling."), {hint->run});
    if (status.core == Core::Halted)
        return hint->message(tr("Core halted"), tr("Sampling starts when the core runs."));
    if (status.core == Core::Held)
        return hint->message(tr("Waiting for the core"), tr("Another core needs to start it."));
    if (status.stream == probe::LiveSampler::Status::Stream::Failed)
        return hint->message(tr("Stream unavailable"), QString::fromStdString(status.streamError), {hint->log});
    hint->message(tr("Waiting for samples…"), {});
}

// Accept one local file. A drop opens it, never moves it or starts a connection.
static QString droppedFile(const QMimeData *data)
{
    const auto urls = data->urls();
    if (urls.size() != 1 || !urls.first().isLocalFile())
        return {};
    const QFileInfo file(urls.first().toLocalFile());
    const QStringList types{QStringLiteral("elf"), QStringLiteral("axf"), QStringLiteral("out"), QStringLiteral("bmdebug"), QStringLiteral("core")};
    return types.contains(file.suffix(), Qt::CaseInsensitive) && file.isFile() ? file.absoluteFilePath() : QString();
}

void MainWindow::dragEnterEvent(QDragEnterEvent *event)
{
    if (!m_programming && !m_capturing && event->possibleActions().testFlag(Qt::CopyAction) && !droppedFile(event->mimeData()).isEmpty()) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
    }
}

void MainWindow::dropEvent(QDropEvent *event)
{
    const QString path = droppedFile(event->mimeData());
    if (path.isEmpty() || !event->possibleActions().testFlag(Qt::CopyAction) || m_programming || m_capturing || !askStop())
        return;
    bool opened;
    if (path.endsWith(QLatin1String(".bmdebug"), Qt::CaseInsensitive))
        opened = openProject(path);
    else if (path.endsWith(QLatin1String(".core"), Qt::CaseInsensitive))
        opened = openSnapshot(path);
    else {
        opened = openElf(path);
        if (opened)
            setProjectPath({});
    }
    if (opened) {
        event->setDropAction(Qt::CopyAction);
        event->accept();
    }
}
