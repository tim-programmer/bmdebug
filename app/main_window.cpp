#include "app/main_window.h"
#include "app/code_lists.h"
#include "app/log_panel.h"
#include "app/main_area.h"
#include "app/cpu_panel.h"
#include "app/disassembly_panel.h"
#include "app/memory_panel.h"
#include "app/probe_box.h"
#include "app/profile_panel.h"
#include "app/terminal_panel.h"
#include "app/csv.h"
#include "app/debugger.h"
#include "app/event_panel.h"
#include "app/plot_widget.h"
#include "app/expression_list.h"
#include "app/icons.h"
#include "app/spectrum_widget.h"
#include "app/xy_widget.h"
#include "app/variable_model.h"
#include "app/chip_dialog.h"
#include "app/task_load.h"
#include "app/task_panel.h"
#include "app/tool_bar.h"
#include "app/variable_panel.h"
#include "probe/esp_image.h"
#include "probe/faults.h"
#include "probe/log.h"

#include <QRegularExpression>
#include <QPointer>
#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDialogButtonBox>
#include <QDoubleValidator>
#include <QFormLayout>
#include <QDir>
#include <QClipboard>
#include <QMenuBar>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QDockWidget>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QCloseEvent>
#include <QCheckBox>
#include <QActionGroup>
#include <QSaveFile>
#include <QSettings>
#include <QSignalBlocker>
#include <QStatusBar>
#include <QStyle>
#include <QToolButton>
#include <QToolTip>
#include <QTreeView>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <limits>
#include <algorithm>

using State = probe::LiveSampler::State;

static QString spanText(double s)
{
    if (s >= 60)
        return QStringLiteral("%1 min").arg(s / 60, 0, 'g', 3);
    return s < 1 ? QStringLiteral("%1 ms").arg(s * 1000, 0, 'g', 3) : QStringLiteral("%1 s").arg(s, 0, 'g', 3);
}

static QString streamText(const probe::LiveSampler::Status &s)
{
    using Stream = probe::LiveSampler::Status::Stream;
    const QString dot = QStringLiteral("  ·  ");
    switch (s.stream) {
    case Stream::Off: return {};
    case Stream::Waiting: return dot + MainWindow::tr("stream: waiting for the firmware to set it up");
    case Stream::Measuring: return dot + MainWindow::tr("stream: measuring its rate");
    case Stream::Failed: return dot + MainWindow::tr("stream: %1").arg(QString::fromStdString(s.streamError));
    case Stream::Running: break;
    }
    return dot + MainWindow::tr("stream %L1 frames/s, %L2 lost").arg(s.streamHz, 0, 'f', 0).arg(s.streamLost);
}

MainWindow::MainWindow()
{
    setWindowTitle(QStringLiteral("bmdebug"));
    setAcceptDrops(true);
    m_streamHistory.setFrames(true);

    // Variables dock.
    m_variables = new VariablePanel(VariablePanel::Kind::All);
    m_variables->setEnabled(false);
    m_watch = new VariablePanel(VariablePanel::Kind::Watch);
    auto *dock = new QDockWidget(tr("Variables"));
    dock->setObjectName(QStringLiteral("variables"));
    auto *findVariable = new QAction(QIcon::fromTheme(QStringLiteral("edit-find"), style()->standardIcon(QStyle::SP_FileDialogContentsView)), tr("Find variable"), this);
    findVariable->setShortcut(Qt::CTRL | Qt::Key_K);
    findVariable->setToolTip(tr("Search variables and struct members (Ctrl+K)"));
    connect(findVariable, &QAction::triggered, this, [this, dock] {
        dock->show();
        dock->raise();
        m_variables->filter()->setFocus();
        m_variables->filter()->selectAll();
    });
    m_programBox = new QComboBox;
    m_programBox->setToolTip(tr("Whose variables are shown. This follows the core when it halts"));
    m_programBox->hide();
    connect(m_programBox, &QComboBox::activated, this, [this](int i) { showProgram(m_programBox->itemData(i).toString()); });
    auto *variablesSide = new QWidget;
    auto *variablesColumn = new QVBoxLayout(variablesSide);
    variablesColumn->setContentsMargins(0, 0, 0, 0);
    variablesColumn->setSpacing(0);
    variablesColumn->addWidget(m_programBox);
    variablesColumn->addWidget(m_variables);
    m_expression = new QLineEdit;
    m_expression->setAccessibleName(tr("Expression to plot"));
    m_expression->setPlaceholderText(tr("Expression, e.g. (a - b) * 0.1"));
    m_expression->setClearButtonEnabled(true);
    m_expression->setToolTip(tr("Calculated for each sample, with real numbers: + - * / % & | ^ << >> and comparisons,\n"
                                "abs, sqrt, sin, cos, exp, log, log2, log10, floor, min, max, atan2, pow(x, y). Press Enter to plot it"));
    connect(m_expression, &QLineEdit::returnPressed, this, &MainWindow::plotExpression);
    auto *plotExpressionButton = new QToolButton;
    plotExpressionButton->setText(tr("Plot"));
    plotExpressionButton->setToolTip(tr("Plot this expression (Enter)"));
    plotExpressionButton->setEnabled(false);
    connect(plotExpressionButton, &QToolButton::clicked, this, &MainWindow::plotExpression);
    connect(m_expression, &QLineEdit::textChanged, this, [this, plotExpressionButton](const QString &text) {
        plotExpressionButton->setEnabled(!text.trimmed().isEmpty());
        if (text.isEmpty())
            m_changing.clear();
    });
    m_expressionList = new ExpressionList;
    connect(m_expressionList, &ExpressionList::toggled, this, [this](const QString &text, bool on) {
        QString error;
        if (m_expressionTexts.contains(text) && !setPlotted(text, on, &error)) {
            if (!error.isEmpty())
                statusBar()->showMessage(tr("Cannot plot that: %1").arg(error), 15000);
            showExpressions(); // without the tick
        }
    });
    connect(m_expressionList, &ExpressionList::changeRequested, this, &MainWindow::changeExpression);
    connect(m_expressionList, &ExpressionList::removeRequested, this, &MainWindow::removeExpression);
    variablesColumn->addWidget(m_expressionList);
    auto *entry = new QHBoxLayout;
    entry->setContentsMargins(4, 0, 4, 4);
    entry->addWidget(m_expression);
    entry->addWidget(plotExpressionButton);
    variablesColumn->addLayout(entry);
    dock->setWidget(variablesSide);
    addDockWidget(Qt::LeftDockWidgetArea, dock);
    m_watchDock = new QDockWidget(tr("Watch"));
    m_watchDock->setObjectName(QStringLiteral("watch"));
    m_watchDock->setWidget(m_watch);
    addDockWidget(Qt::LeftDockWidgetArea, m_watchDock);
    m_watchDock->hide();
    resizeDocks({dock, m_watchDock}, {420, 200}, Qt::Vertical);
    for (auto *panel : {m_variables, m_watch}) {
        connect(panel, &VariablePanel::toggled, this, &MainWindow::select);
        connect(panel, &VariablePanel::edited, this, &MainWindow::writeValue);
        connect(panel, &VariablePanel::message, this, [this](const QString &text) { statusBar()->showMessage(text, 8000); });
        connect(panel, &VariablePanel::expressionRequested, this, [this](const QString &path) {
            const QString text = m_expression->text();
            m_expression->insert(!text.isEmpty() && m_expression->cursorPosition() > 0 && text[m_expression->cursorPosition() - 1].isLetterOrNumber() ? QLatin1Char(' ') + path : path);
            m_expression->setFocus();
        });
        connect(panel, &VariablePanel::traceRequested, this, &MainWindow::askTraced);
        connect(panel, &VariablePanel::watchRequested, this, &MainWindow::setWatched);
        connect(panel, &VariablePanel::hexadecimalRequested, this, &MainWindow::setHexadecimal);
    }

    m_plot = new PlotWidget(plottedHistories());
    connect(m_plot, &PlotWidget::removeRequested, this, [this](size_t i) {
        if (i < m_selected.size()) {
            const probe::Variable v = m_selected[i]; // select() changes the list
            select(v, false);
        } else if (i -= m_selected.size(); i < m_streamHistory.variables().size()) {
            const probe::Variable v = m_streamHistory.variables()[i];
            showStreamLane(v, false);
        } else if (i -= m_streamHistory.variables().size(); i < m_traced.size()) {
            setTraced(QString::fromStdString(m_traced[i].name), false);
        }
    });

    connect(m_plot, &PlotWidget::changeRequested, this, [this](size_t i) {
        if (const auto lanes = lanesOf(plottedHistories()); i < lanes.size())
            changeExpression(QString::fromStdString(lanes[i].variable().name));
    });

    m_spectrum = new SpectrumWidget(plottedHistories());
    auto *spectrumDock = new QDockWidget(tr("Spectrum"));
    spectrumDock->setObjectName(QStringLiteral("spectrum"));
    spectrumDock->setWidget(m_spectrum);
    addDockWidget(Qt::BottomDockWidgetArea, spectrumDock);
    setCorner(Qt::BottomLeftCorner, Qt::LeftDockWidgetArea);
    spectrumDock->hide();
    connect(m_plot, &PlotWidget::viewMoved, this, [this] { m_spectrum->refresh(m_plot->viewEnd(), true); });

    m_tasks = new TaskPanel;
    m_tasksDock = new QDockWidget(tr("Tasks"));
    m_tasksDock->setObjectName(QStringLiteral("tasks"));
    m_tasksDock->setWidget(m_tasks);
    addDockWidget(Qt::BottomDockWidgetArea, m_tasksDock);
    m_tasksDock->hide();
    m_tasksDock->toggleViewAction()->setVisible(false);
    m_plot->setTaskHistory(&m_taskHistory);
    connect(m_tasks, &TaskPanel::stackRequested, this, &MainWindow::showTask);
    m_tasks->setTimeline(QSettings().value(QStringLiteral("timeline"), true).toBool());
    connect(m_tasks, &TaskPanel::timelineChanged, this, [this](bool on) {
        QSettings().setValue(QStringLiteral("timeline"), on);
        m_traffic->setOn(TrafficPanel::Timeline, on); // the same switch
        updateTimeline();
    });
    m_tasks->setInterrupts(QSettings().value(QStringLiteral("taskInterrupts"), false).toBool());
    connect(m_tasks, &TaskPanel::interruptsChanged, this, [this](bool on) {
        QSettings().setValue(QStringLiteral("taskInterrupts"), on);
        applySelection();
    });
    connect(m_tasksDock->toggleViewAction(), &QAction::toggled, this, &MainWindow::updateTimeline, Qt::QueuedConnection);

    // Source debugger.
    m_debugger = new Debugger(this);
    connect(&m_debugger->gdb(), &GdbSession::framesChanged, this, [this] {
        if (m_wantedTask && m_debugger->gdb().state() == GdbSession::State::Halted)
            showTask(*std::exchange(m_wantedTask, {}));
    }, Qt::QueuedConnection);
    const auto addDock = [&](const QString &title, const char *name, QWidget *widget, Qt::DockWidgetArea area) {
        auto *d = new QDockWidget(title);
        d->setObjectName(QLatin1String(name));
        d->setWidget(widget);
        addDockWidget(area, d);
        d->hide();
        m_sourceDocks.push_back(d);
        return d;
    };
    m_area = new MainArea(m_plot, m_debugger->source());
    setCentralWidget(m_area);
    auto *stackDock = addDock(tr("Call stack"), "stack", m_debugger->stackPanel(), Qt::RightDockWidgetArea);
    auto *localsDock = addDock(tr("Local variables"), "locals", m_debugger->locals(), Qt::RightDockWidgetArea);
    splitDockWidget(stackDock, localsDock, Qt::Vertical);
    resizeDocks({stackDock}, {300}, Qt::Horizontal);
    connect(m_debugger, &Debugger::message, this, [this](const QString &text) { statusBar()->showMessage(text, 8000); });
    m_code = new CodeLists(this);
    for (const auto &[title, name, list] : {std::tuple{tr("Functions"), "functions", m_code->functions()}, {tr("Files"), "files", m_code->files()}}) {
        auto *d = new QDockWidget(title);
        d->setObjectName(QLatin1String(name));
        d->setWidget(list);
        addDockWidget(Qt::LeftDockWidgetArea, d);
        tabifyDockWidget(dock, d);
        connect(d, &QDockWidget::visibilityChanged, m_code, [code = m_code, l = list](bool seen) { code->setSeen(l, seen); });
        connect(m_debugger->source(), list == m_code->files() ? &SourceView::browseFiles : &SourceView::browseFunctions,
                d, [d, l = list] {
                    d->show();
                    d->raise();
                    l->filter()->setFocus();
                    l->filter()->selectAll();
                });
    }
    dock->raise(); // the variables
    connect(m_code, &CodeLists::placeRequested, m_debugger, &Debugger::showPlace);
    connect(m_code, &CodeLists::message, this, [this](const QString &text) { statusBar()->showMessage(text, 8000); });
    m_breaksDock = new QDockWidget(tr("Breakpoints"));
    m_breaksDock->setObjectName(QStringLiteral("breakpoints"));
    m_breaksDock->setWidget(m_debugger->breakpointPanel());
    addDockWidget(Qt::BottomDockWidgetArea, m_breaksDock);
    m_breaksDock->hide();

    m_registers = new RegisterPanel;
    m_registersDock = new QDockWidget(tr("Peripherals"));
    m_registersDock->setObjectName(QStringLiteral("registers"));
    m_registersDock->setWidget(m_registers);
    addDockWidget(Qt::RightDockWidgetArea, m_registersDock);
    m_registersDock->hide();
    connect(m_registersDock, &QDockWidget::visibilityChanged, this, &MainWindow::loadRegisters, Qt::QueuedConnection);
    connect(m_registers, &RegisterPanel::chooseChip, this, [this] {
        if (const auto c = askChip()) {
            setChip(*c);
            loadRegisters();
        }
    });
    connect(m_registers, &RegisterPanel::chooseSvd, this, &MainWindow::askSvdFile);
    connect(m_registers, &RegisterPanel::readRequested, this, [this](uint32_t address, uint32_t size) { readRegisters({{address, size}}); });
    connect(m_registers->model(), &RegisterModel::edited, this, &MainWindow::writeRegister);
    connect(m_registers->model(), &RegisterModel::message, this, [this](const QString &text) { statusBar()->showMessage(text, 8000); });
    connect(m_registers->model(), &RegisterModel::keptChanged, this, [this] {
        if (m_registersOf)
            QSettings().setValue(QStringLiteral("snapshotRegisters/") + m_registersOf->name, m_registers->model()->kept());
    });
    m_registersTimer.setInterval(50);
    connect(&m_registersTimer, &QTimer::timeout, this, [this] {
        if (!m_registersLoading.valid() || m_registersLoading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        m_registersTimer.stop();
        if (!m_registersOf) { // another one was chosen meanwhile
            m_registersLoading = {};
            loadRegisters();
            return;
        }
        try {
            m_registers->setMap(m_registersLoading.get());
            m_registers->model()->setRisky(riskyRegisters(m_registersOf->name));
            m_registers->model()->setKept(keptRegisters(m_registersOf->name));
        } catch (const std::exception &e) {
            m_registers->setNote(tr("No registers: %1").arg(QString::fromLocal8Bit(e.what())), true);
        }
        loadRegisters(); // the chip may have changed meanwhile
    });
    m_disassembly = new DisassemblyPanel(m_debugger->gdb());
    m_cpu = new CpuPanel(m_debugger->gdb());
    const auto addPanel = [&](const QString &title, const char *name, QWidget *widget, Qt::DockWidgetArea area) {
        auto *d = new QDockWidget(title);
        d->setObjectName(QLatin1String(name));
        d->setWidget(widget);
        addDockWidget(area, d);
        d->hide();
        return d;
    };
    for (size_t i = 0; i < kMemories; i++) {
        auto *m = m_memories[i] = new MemoryPanel;
        m->resolve = [this](const QString &text) { return addressOf(text); };
        const QString number = QString::number(i + 1);
        m_memoryDocks[i] = addPanel(i ? tr("Memory %1").arg(number) : tr("Memory"), i ? qPrintable(QStringLiteral("memory") + number) : "memory", m, Qt::BottomDockWidgetArea);
        const QString key = QStringLiteral("memoryRate") + number;
        m->setRate(QSettings().value(key, 5).toDouble());
        connect(m, &MemoryPanel::rateChanged, this, [m, key] {
            if (m->updating())
                QSettings().setValue(key, m->rate());
        });
        connect(m, &MemoryPanel::againRequested, this, [this, i] { m_sampler.refresher(i).again(); });
    }
    connect(qApp, &QApplication::focusChanged, this, [this](const QWidget *, const QWidget *now) {
        for (size_t i = 0; now && i < kMemories; i++)
            if (m_memories[i]->isAncestorOf(now))
                m_memoryUsed = i;
    });
    m_xy = new XyWidget(plottedHistories());
    auto *xy = addPanel(tr("XY plot"), "xy", m_xy, Qt::RightDockWidgetArea)->toggleViewAction();
    xy->setShortcut(Qt::ALT | Qt::Key_9);
    xy->setToolTip(tr("One plotted variable against another (Alt+9)"));
    addAction(xy);
    connect(m_plot, &PlotWidget::viewMoved, this, [this] { refreshXy(true); });
    connect(m_plot, &PlotWidget::markersChanged, this, [this] { refreshXy(true); });
    m_disassemblyDock = addPanel(tr("Disassembly"), "disassembly", m_disassembly, Qt::RightDockWidgetArea);
    m_cpuDock = addPanel(tr("CPU registers"), "cpu", m_cpu, Qt::RightDockWidgetArea);
    m_profilePanel = new ProfilePanel;
    m_profileDock = addPanel(tr("Profile"), "profile", m_profilePanel, Qt::RightDockWidgetArea);
    connect(m_profilePanel, &ProfilePanel::startOver, this, [this] {
        if (m_recording) {
            statusBar()->showMessage(tr("This is a snapshot, so nothing more is counted."), 8000);
            return;
        }
        m_profile.clear();
        m_profileTimer.invalidate();
    });
    connect(m_profilePanel, &ProfilePanel::rangeChanged, this, [this] { m_profileTimer.invalidate(); });
    connect(m_profilePanel, &ProfilePanel::placeRequested, this, [this](const QString &file, int line) {
        m_debugger->showPlace(file, line, {}); // the path is that of the ELF
    });
    connect(m_profilePanel, &ProfilePanel::codeRequested, m_cpu, &CpuPanel::codeRequested);
    m_traffic = new TrafficPanel;
    m_traffic->setOn(TrafficPanel::Timeline, QSettings().value(QStringLiteral("timeline"), true).toBool());
    m_trafficDock = addPanel(tr("Bandwidth"), "bandwidth", m_traffic, Qt::RightDockWidgetArea);
    connect(m_traffic, &TrafficPanel::switched, this, &MainWindow::trafficSwitched);
    m_log = new LogPanel;
    m_logDock = addPanel(tr("Log"), "log", m_log, Qt::BottomDockWidgetArea);
    connect(m_debugger, &Debugger::logWanted, this, [this] {
        m_logDock->show();
        m_logDock->raise();
    });
    connect(&m_debugger->gdb(), &GdbSession::logged, m_log, [this](const QString &text) { m_log->add(QStringLiteral("» ") + text); });
    connect(statusBar(), &QStatusBar::messageChanged, m_log, [this](const QString &text) {
        if (!text.isEmpty())
            m_log->add(text);
    });
    m_eventPanel = new EventPanel;
    m_eventDock = addPanel(tr("Events"), "events", m_eventPanel, Qt::BottomDockWidgetArea);
    tabifyDockWidget(m_tasksDock, m_eventDock);
    tabifyDockWidget(m_tasksDock, m_logDock);
    connect(m_eventPanel, &EventPanel::startOver, this, [this] {
        if (m_recording) {
            statusBar()->showMessage(tr("This is a snapshot, so nothing more is counted."), 8000);
            return;
        }
        m_eventLog.startOver();
        m_eventTimer.invalidate();
    });
    connect(m_eventPanel, &EventPanel::timeRequested, this, [this](double t) {
        const auto range = m_plot->recorded();
        if (!range || t < range->first)
            statusBar()->showMessage(tr("That was at %1 s, before what is kept for the plot.").arg(t, 0, 'f', 3), 8000);
        else
            m_plot->showTime(t);
    });
    m_terminal = new TerminalPanel;
    m_terminalDock = addPanel(tr("Terminal"), "terminal", m_terminal, Qt::BottomDockWidgetArea);
    connect(m_terminal, &TerminalPanel::entered, this, &MainWindow::sendRtt);
    m_terminal->setSurroundings({.shown = [this] { return !m_terminalDock->isHidden(); },
                                 .now = [this]() -> std::optional<double> {
                                     if (m_sampler.status().state != State::Running || m_sampler.status().recorded || m_history.empty())
                                         return std::nullopt;
                                     return m_history.time(m_history.end() - 1);
                                 },
                                 .espressif = [this]() -> std::optional<std::string> {
                                     if (probe::Endpoint::Kind(m_kind->currentData().toInt()) != probe::Endpoint::Kind::EspJtag || m_sampler.status().recorded || rttAddress())
                                         return std::nullopt;
                                     return m_probe->id();
                                 }});
    const auto say = [this](const QString &text) { statusBar()->showMessage(text, 8000); };
    for (const auto *m : m_memories) {
        connect(m->view(), &MemoryView::edited, this, &MainWindow::writeValue);
        connect(m->view(), &MemoryView::message, this, say);
    }
    connect(m_disassembly, &DisassemblyPanel::message, this, say);
    connect(m_disassembly, &DisassemblyPanel::breakpointToggled, m_debugger, qOverload<quint32>(&Debugger::toggleBreakpoint));
    connect(m_cpu, &CpuPanel::memoryRequested, this, [this](uint32_t address) { showMemory(QStringLiteral("0x%1").arg(address, 8, 16, QLatin1Char('0'))); });
    connect(m_cpu, &CpuPanel::codeRequested, this, [this](uint32_t address) {
        m_disassemblyDock->show();
        m_disassemblyDock->raise();
        m_disassembly->open(QStringLiteral("0x%1").arg(address, 8, 16, QLatin1Char('0')));
    });
    for (auto *panel : {m_variables, m_watch})
        connect(panel, &VariablePanel::memoryRequested, this, &MainWindow::showMemory);
    connect(m_debugger, &Debugger::sourceWanted, this, [this] { showSource(true); });
    connect(&m_debugger->gdb(), &GdbSession::framesChanged, this, [this] {
        const auto &gdb = m_debugger->gdb();
        if (gdb.state() == GdbSession::State::Halted && (gdb.stopBreakpoint() || (gdb.faulted() && m_sourceAction->isChecked())) && !gdb.frames().empty())
            showSource(true); // to show where that is
    });
    for (auto *panel : {m_variables, m_watch})
        connect(panel, &VariablePanel::breakRequested, this, [this](const QString &path) {
            m_breaksDock->show();
            updateGdb();
            m_debugger->addBreakpoint(path, GdbSession::Breakpoint::Kind::Write);
        });
    connect(m_debugger, &Debugger::breakpointAdded, this, [this] {
        if (m_sampler.status().state == State::Running && !m_debugger->gdb().attached())
            attachDebugger(m_sampler.status().core != probe::RunControl::State::Halted);
    });
    connect(&m_debugger->gdb(), &GdbSession::stateChanged, this, [this] { showStatus(m_sampler.status()); });
    connect(m_debugger, &Debugger::hovered, this, &MainWindow::showValueAt);
    connect(m_debugger, &Debugger::expressionMenu, this, [this](QMenu *menu, const QString &expression) {
        if (shown().node(expression.toStdString()))
            menu->addAction(tr("Watch %1").arg(expression), this, [this, expression] { setWatched(expression, true); });
        const auto variable = shown().find(expression.toStdString());
        if (!variable)
            return;
        const bool on = std::find(m_selected.begin(), m_selected.end(), *variable) == m_selected.end();
        menu->addAction((on ? tr("Plot %1") : tr("Stop plotting %1")).arg(expression), this,
                        [this, v = *variable, on] { select(v, on); });
        menu->addSeparator();
    });

    // Toolbar.
    auto *bar = new ToolBar(tr("Main"));
    addToolBar(bar);
    bar->setObjectName(QStringLiteral("main"));
    auto *open = new QAction(QIcon::fromTheme(QStringLiteral("document-open"), style()->standardIcon(QStyle::SP_DialogOpenButton)), tr("Open ELF…"), this);
    open->setToolTip(tr("Open a firmware ELF (Ctrl+O)"));
    auto *openButton = new QToolButton;
    openButton->setDefaultAction(open);
    openButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    openButton->setPopupMode(QToolButton::MenuButtonPopup);
    m_openMenu = new QMenu(openButton);
    m_openMenu->setToolTipsVisible(true);
    connect(m_openMenu, &QMenu::aboutToShow, this, &MainWindow::fillProgramMenu);
    openButton->setMenu(m_openMenu);
    bar->addWidget(openButton);
    addAction(open);
    open->setShortcut(QKeySequence::Open);
    connect(open, &QAction::triggered, this, [this] {
        const QString path = askElf(tr("Open firmware ELF"));
        if (!path.isEmpty() && askStop() && openElf(path))
            setProjectPath({}); // Save must not write over one of something else
    });
    auto *exportButton = new QToolButton;
    exportButton->setText(tr("Export CSV"));
    exportButton->setToolTip(tr("Export the visible samples (Ctrl+E) or all recorded samples (Ctrl+Shift+E)"));
    exportButton->setIcon(QIcon::fromTheme(QStringLiteral("document-export"), drawnIcon(Drawn::Export)));
    exportButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    exportButton->setPopupMode(QToolButton::InstantPopup);
    auto *exportMenu = new QMenu(exportButton);
    m_exportView = exportMenu->addAction(tr("Visible part of the plot…"), this, [this] { askExport(true); });
    m_exportView->setShortcut(Qt::CTRL | Qt::Key_E);
    m_exportAll = exportMenu->addAction(tr("Everything recorded…"), this, [this] { askExport(false); });
    m_exportAll->setShortcut(Qt::CTRL | Qt::SHIFT | Qt::Key_E);
    addActions({m_exportView, m_exportAll}); // so the shortcuts work with the menu closed
    exportButton->setMenu(exportMenu);
    connect(m_exportAll, &QAction::enabledChanged, exportButton, &QToolButton::setEnabled);
    m_programAction = new QAction(this);
    m_programAction->setShortcut(Qt::CTRL | Qt::Key_P);
    connect(m_programAction, &QAction::triggered, this, &MainWindow::program);
    auto *programButton = new QToolButton;
    programButton->setDefaultAction(m_programAction);
    programButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    programButton->setPopupMode(QToolButton::MenuButtonPopup);
    auto *programMenu = new QMenu(programButton);
    m_stopAtMain = programMenu->addAction(tr("Stop at main afterwards"));
    m_stopAtMain->setCheckable(true);
    m_stopAtMain->setChecked(QSettings().value(QStringLiteral("stopAtMain"), false).toBool());
    connect(m_stopAtMain, &QAction::toggled, this, [](bool on) { QSettings().setValue(QStringLiteral("stopAtMain"), on); });
    m_programAll = programMenu->addAction(tr("Write the other programs too"));
    m_programAll->setCheckable(true);
    m_programAll->setVisible(false);
    m_programAll->setChecked(QSettings().value(QStringLiteral("programAll"), false).toBool());
    connect(m_programAll, &QAction::toggled, this, [](bool on) { QSettings().setValue(QStringLiteral("programAll"), on); });
    m_chipAction = programMenu->addAction(QString(), this, [this] { askChip(); });
    connect(programMenu, &QMenu::aboutToShow, this, [this] {
        const auto c = chip();
        m_chipAction->setText(c ? tr("Chip: %1…").arg(c->name) : tr("Chip…"));
    });
    programButton->setMenu(programMenu);
    bar->addWidget(programButton);
    addAction(m_programAction);
    bar->addSeparator();
    m_run = bar->addAction(QString());
    m_run->setShortcut(Qt::Key_F5);
    connect(m_run, &QAction::triggered, this, [this] {
        const State s = m_sampler.status().state;
        s == State::Running || s == State::Connecting ? void(askStop()) : start();
    });
    m_pause = bar->addAction(QString());
    m_pause->setCheckable(true);
    m_pause->setShortcut(Qt::Key_F6);
    const auto showPause = [this](bool paused) {
        m_pause->setText(paused ? tr("Resume plot") : tr("Freeze plot"));
        m_pause->setIcon(paused ? QIcon::fromTheme(QStringLiteral("media-playback-start"), style()->standardIcon(QStyle::SP_MediaPlay))
                                : QIcon::fromTheme(QStringLiteral("media-playback-pause"), style()->standardIcon(QStyle::SP_MediaPause)));
        m_pause->setToolTip(paused ? tr("Return to the latest samples (F6)") : tr("Hold the plot still while sampling continues (F6)"));
    };
    showPause(false);
    connect(m_pause, &QAction::toggled, this, showPause);
    connect(m_pause, &QAction::toggled, m_plot, &PlotWidget::setPaused);
    connect(m_plot, &PlotWidget::pausedChanged, m_pause, &QAction::setChecked);
    m_clearPlot = new QAction(QIcon::fromTheme(QStringLiteral("edit-clear-history")), tr("Reset the plot's data"), this);
    m_clearPlot->setToolTip(tr("Forgets all samples so far. Sampling goes on, and what is plotted stays"));
    connect(m_clearPlot, &QAction::triggered, this, &MainWindow::clearPlot);
    m_markers = new QAction(drawnIcon(Drawn::Markers), tr("Measure with two markers"), this);
    m_markers->setIconText(tr("Markers"));
    m_markers->setCheckable(true);
    m_markers->setShortcut(Qt::CTRL | Qt::Key_M);
    m_markers->setToolTip(tr("Measure between two markers (Ctrl+M). Drag them to snap to events, or hold Shift to move freely"));
    connect(m_markers, &QAction::triggered, this, [this](bool on) {
        if (on)
            m_plot->placeMarkers();
        else
            m_plot->setMarkers({});
        m_markers->setChecked(m_plot->markers().has_value()); // not without samples
    });
    connect(m_plot, &PlotWidget::markersChanged, m_markers, &QAction::setChecked);
    m_statistics = new QAction(drawnIcon(Drawn::Statistics), tr("Statistics"), this);
    m_statistics->setCheckable(true);
    m_statistics->setShortcut(Qt::CTRL | Qt::Key_I);
    m_statistics->setToolTip(tr("Show the minimum, maximum, mean and RMS in the plot or between the markers (Ctrl+I)"));
    connect(m_statistics, &QAction::toggled, this, [this](bool on) {
        m_plot->setStatistics(on);
        QSettings().setValue(QStringLiteral("plotStatistics"), on);
    });
    m_statistics->setChecked(QSettings().value(QStringLiteral("plotStatistics"), false).toBool());
    m_noTrigger = new QAction(tr("Remove the trigger"), this);
    m_noTrigger->setEnabled(false);
    connect(m_noTrigger, &QAction::triggered, this, [this] { setTrigger({}); });
    connect(m_plot, &PlotWidget::triggerRequested, this, &MainWindow::askTrigger);
    connect(m_plot, &PlotWidget::pausedChanged, this, [this](bool paused) {
        if (!m_trigger || m_triggering)
            return;
        if (paused)
            m_trigger->hold();
        else
            m_trigger->arm();
        m_plot->setTrigger(m_trigger->setup());
    });
    connect(m_plot, &PlotWidget::viewMoved, this, [this] {
        if (m_trigger && !m_triggering && m_plot->paused())
            m_trigger->hold(); // it is being looked at
    });
    for (auto *a : {m_markers, m_statistics, m_noTrigger, m_clearPlot}) // for its context menu
        m_plot->addAction(a);
    auto *rates = new QMenu(tr("Samples kept in the plot"), this);
    rates->setToolTipsVisible(true);
    m_plotRates = new QActionGroup(this);
    for (const int n : {0, 10'000, 1000, 100, 10, 1}) {
        auto *a = rates->addAction(n ? tr("%L1 per second").arg(n) : tr("All of them"));
        a->setToolTip(tr("The plot has room for about a million samples of each variable. With fewer of them, it goes back further. If you show more than fits, fewer are kept anyway, but at least 17,000"));
        a->setCheckable(true);
        a->setData(double(n));
        m_plotRates->addAction(a);
    }
    connect(m_plotRates, &QActionGroup::triggered, this, [this](const QAction *a) { setPlotRate(a->data().toDouble()); });
    setPlotRate(QSettings().value(QStringLiteral("plotRate")).toDouble());
    m_plot->insertAction(m_clearPlot, rates->menuAction());
    auto *spectrum = spectrumDock->toggleViewAction();
    spectrum->setIcon(QIcon::fromTheme(QStringLiteral("view-object-histogram-linear"), QIcon::fromTheme(QStringLiteral("office-chart-line"), drawnIcon(Drawn::Spectrum))));
    spectrum->setShortcut(Qt::Key_F7);
    spectrum->setToolTip(tr("Show the frequency spectrum of a plotted variable (F7)"));
    auto *tasks = m_tasksDock->toggleViewAction();
    tasks->setIcon(QIcon::fromTheme(QStringLiteral("view-list-details"), drawnIcon(Drawn::Tasks)));
    tasks->setToolTip(tr("Show the tasks of the program's RTOS"));
    // Remember it when the user closes the panel, but not when a program without an RTOS does.
    connect(tasks, &QAction::toggled, this, [this](bool on) {
        if (m_rtos && isVisible())
            QSettings().setValue(QStringLiteral("showTasks"), on);
    });
    m_sourceAction = new QAction(QIcon::fromTheme(QStringLiteral("format-text-code"), QIcon::fromTheme(QStringLiteral("text-x-csrc"), drawnIcon(Drawn::Source))),
                                 tr("Source"), this);
    m_sourceAction->setCheckable(true);
    m_sourceAction->setShortcut(Qt::Key_F4);
    m_sourceAction->setToolTip(tr("Show source, call stack and local variables (F4). The source is in the middle, next to the plot"));
    connect(m_sourceAction, &QAction::triggered, this, [this](bool on) {
        // If it is behind the plot, then it is wanted in front, not gone.
        const bool behind = m_area->sourceOn() && !m_area->isSourceShown();
        showSource(on || behind);
    });
    auto *registers = m_registersDock->toggleViewAction();
    registers->setToolTip(tr("The chip's peripheral registers"));
    auto *profile = m_profileDock->toggleViewAction();
    profile->setIcon(QIcon::fromTheme(QStringLiteral("office-chart-bar"), QIcon::fromTheme(QStringLiteral("view-statistics"), drawnIcon(Drawn::Profile))));
    profile->setShortcut(Qt::ALT | Qt::Key_5);
    profile->setToolTip(tr("Which functions take the time (Alt+5)"));
    connect(profile, &QAction::toggled, this, &MainWindow::updateProfile, Qt::QueuedConnection);
    auto *terminal = m_terminalDock->toggleViewAction();
    terminal->setIcon(QIcon::fromTheme(QStringLiteral("utilities-terminal"), drawnIcon(Drawn::Terminal)));
    terminal->setShortcut(Qt::ALT | Qt::Key_4);
    terminal->setToolTip(tr("What the firmware prints through SEGGER RTT or a serial port (Alt+4)"));
    auto *events = m_eventDock->toggleViewAction();
    events->setIcon(QIcon::fromTheme(QStringLiteral("view-calendar-timeline"), drawnIcon(Drawn::Events)));
    events->setShortcut(Qt::ALT | Qt::Key_6);
    events->setToolTip(tr("Tasks, interrupts and messages that the firmware records with SEGGER SystemView (Alt+6)"));
    connect(events, &QAction::toggled, this, &MainWindow::updateEvents, Qt::QueuedConnection);
    connect(events, &QAction::triggered, this, [this](bool on) {
        if (on)
            m_eventDock->raise();
    });
    auto *machine = new QToolButton;
    machine->setText(tr("Machine"));
    machine->setIcon(drawnIcon(Drawn::Chip));
    machine->setToolTip(tr("Memory, instructions and registers"));
    machine->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    machine->setPopupMode(QToolButton::InstantPopup);
    auto *machineMenu = new QMenu(machine->text(), machine);
    machineMenu->setIcon(machine->icon());
    for (auto *d : {m_registersDock, m_cpuDock, m_disassemblyDock, m_memoryDocks[0], m_memoryDocks[1], m_memoryDocks[2], m_memoryDocks[3]})
        machineMenu->addAction(d->toggleViewAction());
    m_cpuDock->toggleViewAction()->setShortcut(Qt::ALT | Qt::Key_1);
    m_memoryDocks[0]->toggleViewAction()->setShortcut(Qt::ALT | Qt::Key_2);
    m_disassemblyDock->toggleViewAction()->setShortcut(Qt::ALT | Qt::Key_3);
    for (auto *d : {m_cpuDock, m_memoryDocks[0], m_disassemblyDock})
        addAction(d->toggleViewAction()); // for the shortcuts
    for (auto *d : {m_cpuDock, m_disassemblyDock}) // these come from GDB
        connect(d->toggleViewAction(), &QAction::toggled, this, &MainWindow::updateGdb, Qt::QueuedConnection);
    machine->setMenu(machineMenu);
    auto *breaks = m_breaksDock->toggleViewAction();
    breaks->setIcon(QIcon::fromTheme(QStringLiteral("breakpoint"), drawnIcon(Drawn::Breakpoint)));
    breaks->setShortcut(Qt::CTRL | Qt::Key_B);
    breaks->setToolTip(tr("Show the breakpoints, and add some for code or data (Ctrl+B)"));
    connect(breaks, &QAction::toggled, this, &MainWindow::updateGdb, Qt::QueuedConnection); // the dock follows after this

    // Keep each label with its field, including when the toolbar overflows.
    const auto field = [bar](const QString &name, QWidget *widget, QWidget *extra = nullptr) {
        auto *group = new QWidget;
        auto *row = new QHBoxLayout(group);
        row->setContentsMargins(4, 0, 0, 0);
        auto *label = new QLabel(name);
        label->setBuddy(widget);
        row->addWidget(label);
        row->addWidget(widget);
        if (extra)
            row->addWidget(extra);
        return bar->addWidget(group);
    };
    m_span = new QComboBox;
    m_span->setObjectName(QStringLiteral("timeSpan"));
    m_span->setToolTip(tr("Time across the plot. Scroll to zoom or drag to look back.\n"
                          "On the plot, use + and − to zoom, Left and Right to pan and End to follow live samples."));
    for (double s : {0.01, 0.05, 0.1, 0.5, 1.0, 5.0, 10.0, 30.0, 60.0, 300.0, 1800.0})
        m_span->addItem(spanText(s), s);
    m_span->setCurrentIndex(m_span->findData(m_plot->span()));
    m_span->setPlaceholderText(QStringLiteral("0.0000 ms")); // room for zoomed values
    field(tr("Time span"), m_span);
    connect(m_span, &QComboBox::activated, this, [this] { m_plot->setSpan(m_span->currentData().toDouble()); });
    connect(m_plot, &PlotWidget::spanChanged, this, [this](double s) {
        m_span->setPlaceholderText(spanText(s));
        m_span->setCurrentIndex(m_span->findData(s)); // -1 shows the placeholder
        fitKept();
    });

    // Second toolbar: the connection and run control.
    addToolBarBreak();
    auto *debug = new ToolBar(tr("Debug"));
    addToolBar(debug);
    debug->setObjectName(QStringLiteral("debug"));
    debug->addWidget(new QLabel(tr(" Connect with ")));
    m_kind = new QComboBox;
    m_kind->setAccessibleName(tr("Connection type"));
    m_kind->addItem(tr("CMSIS-DAP probe"), int(probe::Endpoint::Kind::CmsisDap));
    m_kind->addItem(tr("J-Link"), int(probe::Endpoint::Kind::JLink));
    m_kind->addItem(tr("GDB server"), int(probe::Endpoint::Kind::GdbServer));
    m_kind->addItem(tr("Espressif USB JTAG"), int(probe::Endpoint::Kind::EspJtag));
    m_kind->setToolTip(tr("Takes effect when you next connect. A GDB server is another program, such as OpenOCD,\n"
                          "pyOCD or SEGGER's. Most of them halt the core for a moment on connecting. The last one is built into\n"
                          "chips such as the ESP32-C6, whose own USB port has to be connected."));
    debug->addWidget(m_kind);
    connect(m_kind, &QComboBox::currentIndexChanged, this, &MainWindow::showEndpoint);
    m_probe = new ProbeBox;
    m_probe->setAccessibleName(tr("Probe"));
    m_probe->setMaximumWidth(260);
    m_probeAction = debug->addWidget(m_probe);
    m_address = new QLineEdit;
    m_address->setAccessibleName(tr("GDB server address"));
    m_address->setPlaceholderText(tr("host:port"));
    m_address->setMaximumWidth(180);
    m_addressAction = debug->addWidget(m_address);
    m_clockLabel = debug->addWidget(new QLabel(tr("  SWD clock ")));
    m_clock = new QComboBox;
    m_clock->setAccessibleName(tr("SWD clock"));
    for (int mhz : {1, 2, 4, 8, 12, 20})
        m_clock->addItem(tr("%1 MHz").arg(mhz), mhz * 1'000'000);
    m_clock->setToolTip(tr("Takes effect when you next connect. Lower it if a cabled probe gives errors."));
    m_clockAction = debug->addWidget(m_clock);
    m_core = new QComboBox;
    m_core->setAccessibleName(tr("Target core"));
    m_core->setObjectName(QStringLiteral("core"));
    for (int i = 0; i < 4; i++)
        m_core->addItem(tr("Core %1").arg(i), i);
    m_core->setToolTip(tr("Which core of a chip with several. Open the ELF of the program that runs on it.\n"
                          "Takes effect when you next connect. Programs are written to flash through core 0."));
    m_coreAction = debug->addWidget(m_core);
    debug->addSeparator();
    m_halt = debug->addAction(QString());
    m_halt->setShortcut(Qt::Key_F8);
    m_halt->setToolTip(tr("Halt the core or let it continue (F8). Plots pause while it is halted."));
    connect(m_halt, &QAction::triggered, this, &MainWindow::toggleHalt);
    m_step = debug->addAction(QIcon::fromTheme(QStringLiteral("debug-step-instruction"),
                                               drawnIcon(Drawn::Instruction)), tr("Instruction"));
    m_step->setShortcut(Qt::CTRL | Qt::Key_F10);
    m_step->setToolTip(tr("Execute one machine instruction (Ctrl+F10)"));
    connect(m_step, &QAction::triggered, this, [this] {
        if (m_debugger->gdb().attached())
            m_debugger->gdb().stepInstruction();
        else
            request([](probe::RunControl &c) { c.step(); });
    });
    const auto addStep = [&](const char *icon, Drawn drawn, const QString &text, const QKeySequence &key, const QString &tip, void (GdbSession::*f)()) {
        auto *a = new QAction(QIcon::fromTheme(QLatin1String(icon), drawnIcon(drawn)), text, this);
        a->setShortcut(key);
        a->setToolTip(QStringLiteral("%1 (%2)").arg(tip, key.toString(QKeySequence::NativeText)));
        debug->insertAction(m_step, a);
        connect(a, &QAction::triggered, this, [this, f] { (m_debugger->gdb().*f)(); });
        return a;
    };
    m_stepOver = addStep("debug-step-over", Drawn::Over, tr("Over"), Qt::Key_F10, tr("Go to the next line, running calls in between"), &GdbSession::stepOver);
    m_stepInto = addStep("debug-step-into", Drawn::Into, tr("Into"), Qt::Key_F11, tr("Go to the next line, stepping into calls"), &GdbSession::stepInto);
    m_stepOut = addStep("debug-step-out", Drawn::Out, tr("Out"), Qt::SHIFT | Qt::Key_F11, tr("Run until the function returns"), &GdbSession::stepOut);
    m_toggleBreak = new QAction(this);
    m_toggleBreak->setShortcut(Qt::Key_F9);
    addAction(m_toggleBreak);
    connect(m_toggleBreak, &QAction::triggered, m_debugger, &Debugger::toggleBreakpointAtCursor);
    auto *resetButton = m_resetButton = new QToolButton;
    resetButton->setText(tr("Reset"));
    resetButton->setIcon(QIcon::fromTheme(QStringLiteral("view-refresh"), style()->standardIcon(QStyle::SP_BrowserReload)));
    resetButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    resetButton->setPopupMode(QToolButton::InstantPopup);
    auto *resetMenu = new QMenu(resetButton);
    m_reset = resetMenu->addAction(tr("Reset and run"), this, [this] { resetTarget(false); });
    m_reset->setObjectName(QStringLiteral("resetRun"));
    m_resetHalt = resetMenu->addAction(tr("Reset and halt"), this, [this] { resetTarget(true); });
    m_resetHalt->setObjectName(QStringLiteral("resetHalt"));
    m_pinReset = resetMenu->addAction(tr("Reset through the pin"), this, [this] {
        m_sampler.stop();
        start(true);
    });
    m_pinReset->setObjectName(QStringLiteral("pinReset"));
    m_pinReset->setToolTip(tr("Works even if the chip's bus is stuck. A program that was only in RAM is not started again"));
    resetMenu->addSeparator();
    m_catchResets = resetMenu->addAction(tr("Halt when the target resets itself"));
    m_catchResets->setObjectName(QStringLiteral("catchResets"));
    m_catchResets->setCheckable(true);
    m_catchResets->setToolTip(tr("Also catches a watchdog. This may take one of the chip's breakpoints"));
    resetMenu->setToolTipsVisible(true);
    connect(m_catchResets, &QAction::toggled, this, [this](bool on) {
        if (m_sampler.status().state == State::Running)
            request([on](probe::RunControl &c) {
                if (!c.catchResets(on))
                    throw std::runtime_error(tr("a GDB server has no command to catch resets").toLocal8Bit().toStdString());
            });
    });
    m_catchFaults = new QAction(tr("Halt when the program faults"), this);
    m_catchFaults->setObjectName(QStringLiteral("catchFaults"));
    m_catchFaults->setCheckable(true);
    m_catchFaults->setChecked(QSettings().value(QStringLiteral("catchFaults"), true).toBool());
    m_catchFaults->setToolTip(tr("Halts before the handler runs, while the source debugger is connected.\nWith another GDB server, that server decides"));
    connect(m_catchFaults, &QAction::toggled, this, [this](bool on) {
        QSettings().setValue(QStringLiteral("catchFaults"), on);
        if (!m_ownGdb)
            return;
        m_ownGdb->catchFaults(on);
        if (m_debugger->gdb().attached())
            request([on](probe::RunControl &c) { c.catchFaults(on); });
    });
    showBuiltIns();
    for (auto *a : {m_catchFaults, m_catchResets, m_stopAtMain})
        connect(a, &QAction::changed, this, &MainWindow::showBuiltIns);
    connect(m_debugger->breakpointPanel(), &BreakpointPanel::builtInToggled, this, [this](int i, bool on) {
        QAction *const all[] = {m_catchFaults, m_catchResets, m_stopAtMain};
        all[i]->setChecked(on);
    });
    resetButton->setMenu(resetMenu);
    auto *reset = debug->addWidget(resetButton);
    resetButton->setToolTip(tr("Reset the target"));
    auto *snapshotButton = new QToolButton;
    snapshotButton->setText(tr("Snapshot"));
    snapshotButton->setIcon(QIcon::fromTheme(QStringLiteral("camera-photo"), drawnIcon(Drawn::Snapshot)));
    snapshotButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    snapshotButton->setPopupMode(QToolButton::InstantPopup);
    auto *snapshotMenu = new QMenu(snapshotButton);
    m_saveSnapshot = snapshotMenu->addAction(tr("Save…"), this, &MainWindow::askSaveSnapshot);
    m_saveSnapshot->setToolTip(tr("Keeps the RAM and registers of the halted target, to look at later without it.\n"
                                  "That includes keys and passwords, if the firmware has any in RAM"));
    snapshotMenu->addAction(tr("Open…"), this, &MainWindow::askOpenSnapshot)->setToolTip(tr("Shows a snapshot in place of a target"));
    snapshotMenu->setToolTipsVisible(true);
    snapshotButton->setMenu(snapshotMenu);
    snapshotButton->setToolTip(tr("Save or open a snapshot"));
    auto *snapshots = debug->addWidget(snapshotButton);
    debug->addSeparator();
    m_serve = debug->addAction(QIcon::fromTheme(QStringLiteral("network-connect"), drawnIcon(Drawn::Serve)),
                               tr("Serve GDB"));
    m_serve->setCheckable(true);
    connect(m_serve, &QAction::toggled, this, [this](bool on) { serveGdb(on); });
    debug->compactTogether({m_stepOver, m_stepInto, m_stepOut, m_step});
    debug->compactTogether({snapshots, m_serve});
    debug->compactTogether({reset});

    m_stream = new QComboBox;
    m_stream->setObjectName(QStringLiteral("stream"));
    m_stream->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_stream->setToolTip(tr("Follow a block capture stream or an RTT buffer that the firmware writes"));
    m_stream->addItem(tr("None"));
    m_streamFormat = new QLineEdit;
    m_streamFormat->setAccessibleName(tr("Stream format"));
    m_streamFormat->setPlaceholderText(tr("format, e.g. i2i2"));
    m_streamFormat->setMaximumWidth(140);
    m_streamFormat->setToolTip(tr("One pair per channel: i1 i2 i4 signed, u1 u2 u4 unsigned, f4 float.\n"
                                  "Leave empty if the buffer has a J-Scope name such as JScope_i2i2."));
    m_streamFormat->hide();
    m_streamAction = field(tr("Stream"), m_stream, m_streamFormat);
    m_streamAction->setVisible(false);
    connect(m_stream, &QComboBox::activated, this, &MainWindow::streamChosen);
    connect(m_streamFormat, &QLineEdit::editingFinished, this, &MainWindow::streamChosen);
    bar->addActions({m_markers, m_statistics});
    auto *exportCsv = bar->addWidget(exportButton);
    bar->addSeparator();
    bar->addActions({spectrum, m_sourceAction, breaks, terminal, tasks, profile, events});
    auto *hardware = bar->addWidget(machine);
    bar->compactTogether({m_markers, m_statistics, exportCsv});
    bar->compactTogether({breaks, terminal, tasks, profile, events, hardware});
    bar->compactTogether({spectrum, m_sourceAction});

    m_state = new QLabel;
    m_state->setObjectName(QStringLiteral("state"));
    m_warning = new QLabel;
    for (auto *label : {m_state, m_warning}) {
        label->setTextFormat(Qt::PlainText);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        label->setMinimumWidth(0);
    }
    statusBar()->addWidget(m_state, 1);
    statusBar()->addPermanentWidget(m_warning);
    auto *log = m_logDock->toggleViewAction();
    log->setShortcut(Qt::ALT | Qt::Key_7);
    log->setToolTip(tr("What happened so far, to read and copy (Alt+7)"));
    addAction(log);
    connect(log, &QAction::triggered, this, [this](bool on) {
        if (on)
            m_logDock->raise();
    });
    auto *traffic = m_trafficDock->toggleViewAction();
    traffic->setShortcut(Qt::ALT | Qt::Key_8);
    traffic->setToolTip(tr("What is read from the target, how much that is, and switches for it (Alt+8)"));
    addAction(traffic);
    connect(traffic, &QAction::triggered, this, [this](bool on) {
        if (on)
            m_trafficDock->raise();
    });
    auto *logButton = new QToolButton;
    logButton->setDefaultAction(log);
    logButton->setAutoRaise(true);
    statusBar()->addPermanentWidget(logButton);

    QSettings settings;
    setEndpoint(probe::Endpoint::Kind(settings.value(QStringLiteral("connection"), 0).toInt()),
                settings.value(QStringLiteral("gdbServer"), QStringLiteral("localhost:3333")).toString());
    if (m_kind->currentIndex() < 0) // not one of these
        setEndpoint(probe::Endpoint::Kind::CmsisDap);
    serveGdb(settings.value(QStringLiteral("serveGdb"), false).toBool());
    m_clock->setCurrentIndex(std::max(0, m_clock->findData(settings.value(QStringLiteral("swdHz"), 8'000'000))));
    m_core->setCurrentIndex(std::max(0, m_core->findData(settings.value(QStringLiteral("core"), 0))));
    m_spectrum->setPoints(settings.value(QStringLiteral("spectrumPoints"), 8192).toInt());
    m_spectrum->setDecibels(settings.value(QStringLiteral("spectrumDecibels"), true).toBool());
    m_xy->setLines(settings.value(QStringLiteral("xyLines"), false).toBool());
    m_xy->setSameScale(settings.value(QStringLiteral("xySameScale"), false).toBool());
    resize(1200, 720);
    resizeDocks({dock}, {370}, Qt::Horizontal); // room for name, value and a typical type
    restoreGeometry(settings.value(QStringLiteral("geometry")).toByteArray());
    restoreState(settings.value(QStringLiteral("windowState")).toByteArray(), kLayout);
    m_tasksDock->hide(); // until a program has tasks

    m_area->restore(settings.value(QStringLiteral("mainArea")).toByteArray());
    m_sourceAction->setChecked(m_area->sourceOn());
    updateGdb();
    m_timer.setInterval(33);
    connect(&m_timer, &QTimer::timeout, this, &MainWindow::tick);
    setUpScripts();
    setUpFaults();
    setUpMenus(open, programMenu, machineMenu, findVariable);
    showStatus(m_sampler.status());
}

// The same actions as in the toolbars, and what is not used often enough to be there.
void MainWindow::setUpMenus(QAction *openAction, QMenu *programMenu, QMenu *machine, QAction *find)
{
    auto *file = menuBar()->addMenu(tr("&File"));
    file->setToolTipsVisible(true);
    file->addAction(openAction);
    file->addAction(tr("Add a bootloader or other program…"), this, [this] {
        const QString path = askElf(tr("Add a program that is in the same target"));
        if (!path.isEmpty())
            addProgram(path);
    });
    file->addSeparator();
    file->addAction(QIcon::fromTheme(QStringLiteral("project-development-new-template"), QIcon::fromTheme(QStringLiteral("document-new"))), tr("New project…"), this, &MainWindow::askNewProject)->setShortcut(Qt::CTRL | Qt::SHIFT | Qt::Key_N);
    auto *openProject = file->addAction(QIcon::fromTheme(QStringLiteral("project-open"), style()->standardIcon(QStyle::SP_DirOpenIcon)),
                                        tr("Open project…"), this, &MainWindow::askOpenProject);
    openProject->setShortcut(Qt::CTRL | Qt::SHIFT | Qt::Key_O);
    openProject->setToolTip(tr("Open a saved bmdebug project (Ctrl+Shift+O)"));
    auto *recent = file->addMenu(tr("Recent projects"));
    connect(file, &QMenu::aboutToShow, this, [this, recent] { fillRecentProjects(recent); });
    auto *save = file->addAction(QIcon::fromTheme(QStringLiteral("document-save")), tr("Save project"), this, [this] { askSaveProject(false); });
    save->setShortcut(QKeySequence::Save);
    save->setToolTip(tr("Keeps the open programs, the connection, what is plotted and watched, breakpoints and the layout in a file"));
    file->addAction(QIcon::fromTheme(QStringLiteral("document-save-as")), tr("Save project as…"), this, [this] { askSaveProject(true); })->setShortcut(Qt::CTRL | Qt::SHIFT | Qt::Key_S);
    file->addSeparator();
    auto *openSnapshot = file->addAction(QIcon::fromTheme(QStringLiteral("camera-photo"), drawnIcon(Drawn::Snapshot)),
                                         tr("Open snapshot…"), this, &MainWindow::askOpenSnapshot);
    openSnapshot->setToolTip(tr("Inspect a snapshot without a board"));
    auto *snapshot = file->addAction(tr("Save snapshot…"), this, &MainWindow::askSaveSnapshot);
    snapshot->setToolTip(m_saveSnapshot->toolTip());
    connect(file, &QMenu::aboutToShow, this, [this, snapshot] { snapshot->setEnabled(m_saveSnapshot->isEnabled()); });
    auto *exports = file->addMenu(tr("Export CSV"));
    exports->addActions({m_exportView, m_exportAll});
    file->addSeparator();
    auto *quit = file->addAction(QIcon::fromTheme(QStringLiteral("application-exit")), tr("Quit"), this, &QWidget::close);
    quit->setShortcut(QKeySequence::Quit);
    quit->setMenuRole(QAction::QuitRole);

    auto *target = menuBar()->addMenu(tr("&Target"));
    target->setToolTipsVisible(true);
    target->addAction(m_run);
    target->addSeparator();
    target->addActions({m_programAction, m_stopAtMain, m_programAll, m_chipAction});
    connect(target, &QMenu::aboutToShow, programMenu, &QMenu::aboutToShow); // which names the chip
    target->addSeparator();
    target->addActions({m_reset, m_resetHalt, m_pinReset, m_catchResets, m_catchFaults});
    target->addSeparator();
    target->addAction(tr("Open an SVD file…"), this, &MainWindow::askSvdFile)->setToolTip(tr("Takes the peripheral registers from a CMSIS-SVD file"));
    auto *pack = target->addAction(tr("Registers from the CMSIS pack again"), this, [this] { setSvdFile({}); });
    connect(target, &QMenu::aboutToShow, this, [this, pack] { pack->setVisible(!svdFile().isEmpty()); });
    target->addSeparator();
    target->addActions({m_serve, m_allowScripts});
    target->addAction(tr("SWO…"), this, &MainWindow::askSwo)->setToolTip(tr("Receives what the chip sends by itself: text, samples for the profile, and interrupts"));
    auto *whenHalted = target->addMenu(tr("On disconnecting while halted"));
    whenHalted->menuAction()->setObjectName(QStringLiteral("whenHaltedMenu"));
    auto *choices = new QActionGroup(whenHalted);
    for (const auto &[text, value] : {std::pair{tr("Ask"), ""}, {tr("Let it run"), "run"}, {tr("Leave it halted"), "leave"}}) {
        auto *a = whenHalted->addAction(text, this, [v = QString::fromLatin1(value)] { QSettings().setValue(QStringLiteral("whenHalted"), v); });
        a->setCheckable(true);
        a->setData(QString::fromLatin1(value));
        choices->addAction(a);
    }
    connect(whenHalted, &QMenu::aboutToShow, this, [choices] {
        const QString now = QSettings().value(QStringLiteral("whenHalted")).toString();
        for (auto *a : choices->actions())
            a->setChecked(a->data().toString() == now);
    });

    auto *debug = menuBar()->addMenu(tr("&Debug"));
    debug->setToolTipsVisible(true);
    m_toggleBreak->setText(tr("Breakpoint at the cursor"));
    debug->addActions({m_halt, m_stepOver, m_stepInto, m_stepOut, m_step});
    debug->addSeparator();
    debug->addAction(m_toggleBreak);
    debug->addAction(m_explainFault);
    debug->addSeparator();
    debug->addAction(tr("Go to definition"), m_debugger, &Debugger::goToDefinitionAtCursor)->setShortcut(Qt::Key_F12);
    debug->addAction(tr("Back"), m_debugger->source(), &SourceView::back)->setShortcut(Qt::ALT | Qt::Key_Left);
    debug->addAction(tr("Forward"), m_debugger->source(), &SourceView::forward)->setShortcut(Qt::ALT | Qt::Key_Right);

    auto *view = menuBar()->addMenu(tr("&View"));
    view->setToolTipsVisible(true);
    view->addAction(find);
    setUpPlotHint(openAction, openProject, openSnapshot, find);
    view->addSeparator();
    auto *plot = view->addMenu(tr("Plot"));
    plot->setToolTipsVisible(true);
    plot->addAction(m_pause);
    plot->addActions(m_plot->actions());
    view->addAction(m_sourceAction);
    view->addMenu(machine);
    view->addSeparator();
    // In the order of their names. What the source view consists of comes and goes with it.
    QList<QDockWidget *> docks;
    for (auto *d : findChildren<QDockWidget *>(Qt::FindDirectChildrenOnly))
        if (!machine->actions().contains(d->toggleViewAction()) && std::find(m_sourceDocks.begin(), m_sourceDocks.end(), d) == m_sourceDocks.end())
            docks << d;
    std::sort(docks.begin(), docks.end(), [](auto *a, auto *b) { return a->windowTitle().localeAwareCompare(b->windowTitle()) < 0; });
    for (auto *d : std::as_const(docks))
        view->addAction(d->toggleViewAction());
    view->addSeparator();
    auto *bars = view->addMenu(tr("Toolbars"));
    for (auto *b : findChildren<QToolBar *>(Qt::FindDirectChildrenOnly))
        bars->addAction(b->toggleViewAction());

    auto *help = menuBar()->addMenu(tr("&Help"));
    help->addAction(tr("Copy the log"), this, [this] { QGuiApplication::clipboard()->setText(m_log->report()); });
    help->addSeparator();
    help->addAction(tr("About bmdebug"), this, [this] {
        QMessageBox::about(this, tr("About bmdebug"), tr("bmdebug %1\n\nA debugger for Cortex-M with live plots.").arg(LogPanel::version()));
    });
    help->addAction(tr("About Qt"), qApp, &QApplication::aboutQt);
}

MainWindow::~MainWindow()
{
    endScripts();
    stop();
    leaveRecording();
    saveSettings();
}

void MainWindow::saveSettings()
{
    QSettings settings;
    settings.setValue(QStringLiteral("geometry"), saveGeometry());
    settings.setValue(QStringLiteral("windowState"), saveState(kLayout));
    settings.setValue(QStringLiteral("mainArea"), m_area->save());
    settings.setValue(QStringLiteral("swdHz"), m_clock->currentData());
    settings.setValue(QStringLiteral("core"), m_core->currentData());
    settings.setValue(QStringLiteral("connection"), m_kind->currentData());
    settings.setValue(QStringLiteral("gdbServer"), m_address->text());
    settings.setValue(QStringLiteral("serveGdb"), m_gdb != nullptr);
    settings.setValue(QStringLiteral("spectrumPoints"), m_spectrum->points());
    settings.setValue(QStringLiteral("spectrumDecibels"), m_spectrum->decibels());
    settings.setValue(QStringLiteral("xyLines"), m_xy->lines());
    settings.setValue(QStringLiteral("xySameScale"), m_xy->sameScale());
    if (!m_elfPath.isEmpty()) {
        settings.setValue(QStringLiteral("elf"), m_elfOrigin.isEmpty() ? m_elfPath : m_elfOrigin);
        settings.setValue(QStringLiteral("stream"), m_stream->currentIndex() > 0 ? m_stream->currentText() : QString());
        settings.setValue(QStringLiteral("streamFormat"), m_streamFormat->text());
        settings.setValue(QStringLiteral("plotted"), plottedNames());
    }
}

QString MainWindow::askElf(const QString &title)
{
    return QFileDialog::getOpenFileName(this, title, QFileInfo(m_elfPath).path(), tr("Firmware (*.elf *.axf *.out);;All files (*)"));
}

void MainWindow::setProgramAll(bool on) { m_programAll->setChecked(on); }

bool MainWindow::openElf(const QString &path, bool quiet)
{
    probe::Program program;
    try {
        program = probe::readProgram(path.toStdString());
    } catch (const std::exception &e) {
        m_log->add(tr("Cannot open %1: %2").arg(QDir::toNativeSeparators(path), QString::fromLocal8Bit(e.what())), true);
        if (!quiet)
            QMessageBox::warning(this, tr("Cannot open ELF"), QString::fromLocal8Bit(e.what()));
        return false;
    }
    m_log->add(tr("Opened %1").arg(QDir::toNativeSeparators(path)));
    stop();
    leaveRecording();
    m_hover = {};

    QStringList plotted; // carry the selection over to a rebuilt ELF
    for (const auto &v : m_selected)
        plotted << QString::fromStdString(v.name);
    m_rtos.reset();
    m_tasksAsked = false;
    m_shown = nullptr;
    m_others.clear();
    m_program = std::move(program);
    for (auto *m : m_memories)
        m->view()->setEspressif(m_program.espressif);
    auto rtos = probe::findRtos(m_program);
    m_tasks->clear();
    m_tasksDock->toggleViewAction()->setVisible(rtos != nullptr);
    m_tasksDock->setVisible(rtos && QSettings().value(QStringLiteral("showTasks"), true).toBool());
    m_rtos = std::move(rtos);
    m_tasks->setTimelinePossible(m_rtos && !m_rtos->currents().empty());
    m_ran.clear();
    m_seen.clear();
    m_eventLog.forgetNames();
    setTrigger({});
    m_plot->setTasks({});
    if (!m_rtos)
        if (const auto kernel = probe::rtosInSymbols(path.toStdString()); !kernel.empty())
            statusBar()->showMessage(tr("Compile the source files of %1 with -g to see its tasks.").arg(QString::fromStdString(kernel)), 15000);
    m_elfPath = QFileInfo(path).absoluteFilePath();
    m_elfOrigin.clear();
    m_eventLog = {};
    m_eventPanel->clear();
    m_elfTime = QFileInfo(path).lastModified();
    m_elfHash = hashOf(path);
    m_entry = 0;
    try {
        m_entry = probe::readImage(path.toStdString()).entry;
    } catch (const std::exception &) { // nothing to load, but there may be variables to see
    }
    m_lines = std::make_unique<probe::SourceLines>(path.toStdString());
    m_placePc = 1;
    const QStringList traced = tracedNames();
    clearTraced();
    m_selected.clear();
    m_expressions.clear();
    m_streamExpressions.clear();
    m_slots.clear();
    m_expressionTexts = QSettings().value(QStringLiteral("expressions")).toMap().value(m_elfPath).toStringList();

    m_debugger->setElf(m_elfPath);
    QStringList gone;
    for (const QString &other : QSettings().value(QStringLiteral("programs")).toMap().value(m_elfPath).toStringList()) {
        try {
            m_others.push_back(loadOther(other));
        } catch (const std::exception &) { // it may be back next time
            gone << other;
        }
    }
    if (!gone.isEmpty())
        statusBar()->showMessage(tr("Not found: %1").arg(gone.join(QStringLiteral(", "))), 15000);
    showVariables();
    m_variables->setEnabled(true);
    programsChanged();
    loadRegisters(); // it may be for another chip
    describeToGdb();
    m_watchDock->setVisible(m_watch->model()->rowCount() > 0);
    const QString stream = m_stream->currentIndex() > 0 ? m_stream->currentText() : QString();
    m_streams = probe::findStreams(m_program);
    m_streamAction->setVisible(!m_streams.empty());
    m_stream->clear();
    m_stream->addItem(tr("None"));
    for (const auto &s : m_streams)
        m_stream->addItem(QString::fromStdString(s.name));
    if (!setStream(stream, m_streamFormat->text()))
        setStream({});

    m_taskHistory.setVariables({});
    m_profile.forgetPlaces();
    m_profile.clear();
    applySelection();
    updateTimeline();
    for (const auto &name : plotted)
        setPlotted(name, true);
    for (const auto &name : traced)
        setTraced(name, true);

    showTitle();
    showStatus(m_sampler.status());
    return true;
}

bool MainWindow::setPlotted(const QString &name, bool on, QString *error)
{
    const auto find = [this](const std::string &path) {
        auto variable = m_program.find(path);
        for (const auto &o : m_others)
            if (!variable)
                variable = o->program.find(path);
        static const QRegularExpression channel(QStringLiteral("^([\\w$.]+):\\d+$"), QRegularExpression::UseUnicodePropertiesOption);
        if (const auto m = variable ? QRegularExpressionMatch() : channel.match(QString::fromStdString(path)); m.hasMatch()) {
            for (const auto &c : m_streamAll)
                if (c.name == path)
                    return std::optional(c);
            throw std::runtime_error(tr("the stream %1 is not running, or has no such channel. Choose it next to Stream first")
                                         .arg(m.captured(1)).toStdString());
        }
        return variable;
    };
    const auto streams = [this](const probe::Variable &v) { return std::find(m_streamAll.begin(), m_streamAll.end(), v) != m_streamAll.end(); };
    try {
        if (const auto variable = find(name.trimmed().toStdString()))
            return streams(*variable) ? showStreamLane(*variable, on) : select(*variable, on);
        Expression e(name.toStdString(), find);
        const probe::Variable result = e.result();
        const auto channels = std::count_if(e.inputs().begin(), e.inputs().end(), streams);
        if (channels && size_t(channels) < e.inputs().size())
            throw std::runtime_error(tr("streams and variables are sampled at different times, so they do not go together").toStdString());
        auto &all = channels ? m_streamExpressions : m_expressions;
        const auto known = std::find_if(all.begin(), all.end(), [&](const auto &x) { return x.result() == result; });
        if (on && known == all.end())
            all.push_back(std::move(e));
        const bool done = channels ? showStreamLane(result, on) : select(result, on);
        const QString text = QString::fromStdString(result.name);
        if (on && done && !m_expressionTexts.contains(text)) {
            m_expressionTexts << text;
            saveExpressions();
            showExpressions();
        }
        return done;
    } catch (const std::exception &e) {
        if (error)
            *error = QString::fromUtf8(e.what());
        return false;
    }
}

// Of what the stream has, or an expression of that. Without any, the stream ends.
bool MainWindow::showStreamLane(const probe::Variable &lane, bool on)
{
    auto lanes = m_streamHistory.variables();
    const auto it = std::find(lanes.begin(), lanes.end(), lane);
    const auto i = it - lanes.begin();
    if (on && it == lanes.end()) {
        const int slot = freeSlot();
        if (slot < 0) {
            statusBar()->showMessage(tr("At most %1 lines can be plotted. Remove another one first.").arg(PlotWidget::kColors), 5000);
            std::erase_if(m_streamExpressions, [&](const auto &e) { return e.result() == lane; });
            return false;
        }
        lanes.push_back(lane);
        m_streamSlots.push_back(slot);
    } else if (!on && it != lanes.end()) {
        lanes.erase(it);
        m_streamSlots.erase(m_streamSlots.begin() + i);
    }
    if (!on)
        std::erase_if(m_streamExpressions, [&](const auto &e) { return e.result() == lane; });
    if (lanes.empty() && !m_recording)
        return setStream({});
    m_streamHistory.setVariables(lanes);
    updateLanes();
    m_plot->update();
    showStatus(m_sampler.status());
    return true;
}

void MainWindow::plotExpression()
{
    if (m_expression->text().trimmed().isEmpty())
        return;
    const QString old = m_changing;
    // Make room for it, but not for nothing.
    QString error;
    const bool full = freeSlot() < 0 && !old.isEmpty();
    if (full)
        setPlotted(old, false);
    if (!setPlotted(m_expression->text(), true, &error)) {
        if (full)
            setPlotted(old, true);
        if (!error.isEmpty())
            statusBar()->showMessage(tr("Cannot plot that: %1").arg(error), 15000);
        return;
    }
    if (!old.isEmpty() && old != m_expression->text().simplified())
        removeExpression(old);
    statusBar()->clearMessage();
    m_expression->clear();
}

void MainWindow::changeExpression(const QString &text)
{
    m_expression->setText(text);
    m_changing = m_expression->text();
    m_expression->setFocus();
}

void MainWindow::removeExpression(const QString &text)
{
    setPlotted(text, false);
    std::erase_if(m_streamExpressions, [&](const auto &e) { return e.result().name == text.toStdString(); }); // its stream may be off
    m_expressionTexts.removeAll(text);
    saveExpressions();
    showExpressions();
}

void MainWindow::saveExpressions() const
{
    QSettings settings;
    auto all = settings.value(QStringLiteral("expressions")).toMap();
    if (m_expressionTexts.isEmpty())
        all.remove(m_elfPath);
    else
        all[m_elfPath] = m_expressionTexts;
    settings.setValue(QStringLiteral("expressions"), all);
}

void MainWindow::showExpressions()
{
    std::map<QString, QColor> plotted;
    for (size_t i = 0; i < m_selected.size() && i < m_slots.size(); i++)
        plotted[QString::fromStdString(m_selected[i].name)] = PlotWidget::color(m_slots[i], palette());
    for (size_t i = 0; i < m_streamHistory.variables().size() && i < m_streamSlots.size(); i++)
        plotted[QString::fromStdString(m_streamHistory.variables()[i].name)] = PlotWidget::color(m_streamSlots[i], palette());
    m_expressionList->show(m_expressionTexts, plotted);
}

void MainWindow::updateTimeline()
{
    std::vector<probe::Variable> wanted;
    if (m_rtos && !m_tasksDock->isHidden() && m_tasks->timeline() && reads(TrafficPanel::Timeline))
        wanted = m_rtos->currents();
    if (wanted == m_taskHistory.variables())
        return;
    m_taskHistory.setVariables(wanted);
    if (wanted.empty()) {
        m_counted.clear();
        m_tasks->setLoad({});
    }
    applySelection();
    m_plot->update();
}

void MainWindow::showTask(const probe::RtosTask &task)
{
    auto &gdb = m_debugger->gdb();
    m_wantedTask.reset();
    if (m_sampler.status().state != State::Running || m_sampler.status().core != probe::RunControl::State::Halted) {
        statusBar()->showMessage(tr("Halt the core first (F8) to see where a task is."), 8000);
        return;
    }
    statusBar()->clearMessage();
    if (!m_sourceAction->isChecked())
        m_sourceAction->trigger();
    if (gdb.state() != GdbSession::State::Halted) {
        m_wantedTask = task; // GDB connects by itself while the core is halted
        return;
    }
    if (task.state == probe::RtosTask::State::Running)
        gdb.showCore();
    else if (!task.saved.pointer)
        statusBar()->showMessage(tr("The kernel has no task for this, and so no call stack."), 8000);
    else
        gdb.showTask(QString::fromUtf8(task.name), task.saved);
}

CodePlace MainWindow::placeOf(uint32_t address) const
{
    // What runs now comes first, as programs can have code at the same addresses.
    std::vector<const probe::SourceLines *> all{linesOfCore(), m_lines.get()};
    for (const auto &o : m_others)
        all.push_back(o->lines.get());
    for (const auto *lines : all) {
        if (!lines)
            continue;
        const auto place = lines->find(address);
        const auto name = place.function.empty() ? lines->symbol(address) : place.function;
        if (!name.empty())
            return {QString::fromStdString(name), QString::fromStdString(place.file), place.line};
    }
    return {};
}

void MainWindow::updateProfile()
{
    const auto status = m_sampler.status();
    const bool riscv = status.state == State::Running && status.riscv, on = !m_profileDock->isHidden() && !riscv;
    m_profileDock->widget()->setEnabled(!riscv); // such a core does not tell where it is while it runs
    m_profileDock->widget()->setToolTip(riscv ? tr("A RISC-V core does not tell where its program is without halting, so there is no profile") : QString());
    if (const bool swo = on && swoProfile(); swo != m_swoProfile) {
        m_swoProfile = swo;
        if (!m_codeHistory.variables().empty())
            applySelection();
    }
    if (on == m_codeHistory.variables().empty()) {
        m_codeHistory.setVariables(on ? std::vector{Profile::counter()} : std::vector<probe::Variable>());
        applySelection();
    }
    if (!on)
        return;
    m_profile.take(m_codeHistory);
    if (m_codeHistory.empty() || (m_profileTimer.isValid() && m_profileTimer.elapsed() < 500))
        return;
    m_profileTimer.start();
    const double end = m_plot->viewEnd();
    m_profilePanel->show(m_profilePanel->onlyPlot() ? m_profile.between(m_codeHistory, end - m_plot->span(), end) : m_profile.all());
}

bool MainWindow::reads(TrafficPanel::Use use) const
{
    return m_traffic->on(use) || m_sampler.status().recorded; // a snapshot costs nothing
}

void MainWindow::trafficSwitched()
{
    m_tasks->setTimeline(m_traffic->on(TrafficPanel::Timeline));
    updateTimeline();
    applySelection();
    streamChosen();
    updateEvents();
    m_sampler.watcher().clear(); // rather than wait for what is no longer wanted
    m_valueTimer.invalidate();
}

void MainWindow::updateTraffic(const probe::LiveSampler::Status &status)
{
    using T = TrafficPanel;
    constexpr int kEveryMs = 1000;
    if (status.state != State::Running || status.recorded || !status.liveReads) {
        m_trafficTimer.invalidate();
        m_traffic->clear();
        return;
    }
    const auto more = [](uint64_t now, uint64_t &before) { // it can have started over
        const uint64_t from = std::exchange(before, now);
        return now >= from ? now - from : now;
    };
    m_read[T::Events] += more(status.eventBytes, m_eventBytes);
    m_read[T::Stream] += more(status.streamBytes, m_streamBytes);
    m_read[T::Swo] += more(status.swoBytes, m_swoBytes);
    if (!m_trafficTimer.isValid()) {
        m_readBefore = m_read;
        m_trafficTimer.start();
        return;
    }
    if (m_trafficTimer.elapsed() < kEveryMs)
        return;
    const double seconds = double(m_trafficTimer.restart()) / 1000;
    std::array<double, T::Uses> rates;
    const bool halted = status.core == probe::RunControl::State::Halted;
    const double samples = halted ? 0 : m_rate;
    for (size_t i = 0; i < rates.size(); i++)
        rates[i] = double(m_read[i] - m_readBefore[i]) / seconds + samples * m_perSample[i];
    if (status.coreHz > 0) // the cycle counter
        rates[T::Other] += samples * 4;
    m_readBefore = m_read;
    std::array<bool, T::Uses> wanted{};
    for (const auto use : {T::Plot, T::Timeline, T::Profile, T::Script})
        wanted[use] = m_perSample[use] > 0;
    wanted[T::Stream] = m_stream->currentIndex() > 0;
    wanted[T::Events] = !m_eventDock->isHidden();
    wanted[T::Values] = m_variables->isVisible() || m_watch->isVisible();
    wanted[T::Tasks] = m_rtos && m_tasks->isVisible();
    wanted[T::Registers] = m_registers->isVisible();
    wanted[T::Memory] = std::any_of(m_memories.begin(), m_memories.end(), [](const auto *m) { return m->isVisible(); });
    wanted[T::Terminal] = !m_terminalDock->isHidden();
    wanted[T::Swo] = m_swo.on;
    wanted[T::Other] = true;
    m_traffic->show(rates, wanted, samples);
}

void MainWindow::updateLoad()
{
    if (m_taskHistory.variables().empty() || (m_loadTimer.isValid() && m_loadTimer.elapsed() < 250))
        return;
    m_loadTimer.start();
    if (!m_rtos->doubt().empty()) { // nor does what it says is running
        m_tasks->setLoad({});
        m_ran.clear();
        m_plot->setTasks({});
        return;
    }
    const double end = m_plot->viewEnd();
    const auto load = taskLoad(m_taskHistory, end - (m_plot->paused() ? m_plot->span() : 1), end);
    m_tasks->setLoad(load);
    for (const auto &t : m_rtos->tasks())
        m_seen[t.id] = t;
    const auto gone = [&](uint32_t id) {
        if (isInterrupt(id)) // rare ones would come and go
            return !m_tasks->interrupts() && !load.contains(id);
        return !load.contains(id) && std::none_of(m_rtos->tasks().begin(), m_rtos->tasks().end(), [&](const auto &t) { return t.id == id; });
    };
    for (const auto &[id, share] : load)
        m_ran.insert(id);
    std::erase_if(m_ran, gone);
    nameInterrupts();
    std::map<uint32_t, QString> interrupts;
    for (const uint32_t id : m_ran)
        if (isInterrupt(id) && id != kInterrupts)
            interrupts[id] = m_eventLog.name(EventLog::key(EventLog::What::Interrupt, id));
    m_tasks->setInterruptNames(interrupts);
    // The most urgent at the top, and the idle task at the bottom.
    std::vector<PlotWidget::TaskRow> rows;
    for (const uint32_t id : m_ran) {
        if (isInterrupt(id)) {
            rows.push_back({id, id == kInterrupts ? tr("(interrupts)") : interrupts[id], false});
            continue;
        }
        const auto it = m_seen.find(id);
        if (it == m_seen.end() && id < 0x200)
            continue; // the kernel has not started
        rows.push_back({id, it != m_seen.end() ? QString::fromUtf8(it->second.name) : QStringLiteral("0x%1").arg(id, 8, 16, QLatin1Char('0')),
                        it != m_seen.end() && it->second.idle});
    }
    const auto rank = [&](const PlotWidget::TaskRow &r) {
        const auto it = m_seen.find(r.id);
        return std::pair(r.idle, isInterrupt(r.id) ? std::numeric_limits<int>::min() : it != m_seen.end() ? (m_rtos->lowIsUrgent() ? 1 : -1) * int(it->second.basePriority) : 0);
    };
    std::stable_sort(rows.begin(), rows.end(), [&](const auto &a, const auto &b) { return rank(a) < rank(b); });
    m_plot->setTasks(std::move(rows));
}

bool MainWindow::select(const probe::Variable &variable, bool on)
{
    const auto it = std::find(m_selected.begin(), m_selected.end(), variable);
    if (on == (it != m_selected.end()))
        return true;
    if (!on) {
        m_slots.erase(m_slots.begin() + (it - m_selected.begin()));
        m_selected.erase(it);
    } else if (freeSlot() < 0) {
        statusBar()->showMessage(tr("At most %1 variables can be plotted at once.").arg(PlotWidget::kColors), 5000);
        return false;
    } else {
        m_slots.push_back(freeSlot());
        m_selected.push_back(variable);
    }
    applySelection();
    return true;
}

void MainWindow::applySelection()
{
    std::erase_if(m_expressions, [this](const auto &e) { return std::find(m_selected.begin(), m_selected.end(), e.result()) == m_selected.end(); });
    m_history.setVariables(m_selected);
    if (m_recording) { // a column that comes back has to be filled again
        m_recording->samples.fill(m_history);
        m_recording->tasks.fill(m_taskHistory);
        m_recording->code.fill(m_codeHistory);
    }
    updateLanes();
    std::vector<probe::Variable> sampled;
    size_t words = 0; // of the target, as most are only read once
    m_perSample = {};
    const auto add = [&](TrafficPanel::Use use, const std::vector<probe::Variable> &all) {
        if (!reads(use))
            return;
        for (const auto &v : all)
            if (!v.computed() && std::find(sampled.begin(), sampled.end(), v) == sampled.end()) {
                const size_t before = std::exchange(words, 0);
                sampled.push_back(v);
                const probe::WordPlan plan(sampled);
                words = plan.addresses().size();
                m_perSample[use] += double(4 * (words - before));
            }
    };
    add(TrafficPanel::Plot, m_selected);
    for (const auto &e : m_expressions)
        add(TrafficPanel::Plot, e.inputs());
    add(TrafficPanel::Timeline, m_taskHistory.variables());
    if (!m_taskHistory.variables().empty() && m_tasks->interrupts())
        add(TrafficPanel::Timeline, {kActive});
    if (!m_swoProfile)
        add(TrafficPanel::Profile, m_codeHistory.variables());
    add(TrafficPanel::Script, m_scriptVariables);
    if (!sampled.empty() && !m_others.empty()) // tells with each sample which program it is from
        add(TrafficPanel::Other, {kVectors});
    m_sampler.setVariables(sampled);
    showStatus(m_sampler.status());
    showMarks();
}

// The lowest colour not in use, so that the others keep theirs. -1 if there is none left.
int MainWindow::freeSlot() const
{
    for (int slot = 0; slot < PlotWidget::kColors; slot++)
        if (std::find(m_slots.begin(), m_slots.end(), slot) == m_slots.end() &&
            std::find(m_streamSlots.begin(), m_streamSlots.end(), slot) == m_streamSlots.end() &&
            std::find(m_writeSlots.begin(), m_writeSlots.end(), slot) == m_writeSlots.end())
            return slot;
    return -1;
}

void MainWindow::updateLanes()
{
    std::vector<int> all = m_slots;
    all.insert(all.end(), m_streamSlots.begin(), m_streamSlots.end());
    all.insert(all.end(), m_writeSlots.begin(), m_writeSlots.end());
    m_plot->setColors(all);
    m_spectrum->setColors(all);
    m_xy->setColors(all);
    showExpressions();
}

bool MainWindow::setStream(const QString &name, const QString &format)
{
    const int index = name.isEmpty() ? 0 : m_stream->findText(name);
    if (index < 0)
        return false;
    m_stream->setCurrentIndex(index);
    m_streamFormat->setText(format);
    streamChosen();
    return true;
}

void MainWindow::streamChosen()
{
    std::optional<probe::StreamSource> source;
    if (const int i = m_stream->currentIndex(); i > 0) {
        source = m_streams[size_t(i - 1)];
        source->format = m_streamFormat->text().trimmed().toStdString();
        if (source->kind == probe::StreamSource::Kind::Bmd)
            source->format.clear();
    }
    m_streamFormat->setVisible(source && source->kind == probe::StreamSource::Kind::Rtt);
    if (!source)
        setStreamChannels({});
    else
        m_streamAll.clear(); // so that channels which were taken off come back
    m_sampler.setStream(reads(TrafficPanel::Stream) ? std::move(source) : std::nullopt);
    showStatus(m_sampler.status());
}

void MainWindow::setStreamChannels(const std::vector<probe::Variable> &channels)
{
    if (channels == m_streamAll)
        return;
    m_streamAll = channels;
    m_streamHistory.clear();
    m_streamSlots.clear();
    std::vector<probe::Variable> shown, wanted = channels;
    for (const auto &e : m_streamExpressions)
        if (std::all_of(e.inputs().begin(), e.inputs().end(), [&](const auto &v) { return std::find(channels.begin(), channels.end(), v) != channels.end(); }))
            wanted.push_back(e.result());
    for (const auto &c : wanted) {
        const int slot = freeSlot();
        if (slot < 0) {
            statusBar()->showMessage(tr("Showing %1 of %2 channels: at most %3 lines fit. Untick some variables "
                                        "and choose the stream again.")
                                         .arg(shown.size()).arg(wanted.size()).arg(PlotWidget::kColors), 8000);
            break;
        }
        shown.push_back(c);
        m_streamSlots.push_back(slot);
    }
    m_streamHistory.setVariables(shown);
    updateLanes();
}

void MainWindow::showMarks()
{
    std::vector<QColor> colors;
    for (int slot : m_slots)
        colors.push_back(PlotWidget::color(slot, palette()));
    for (auto *panel : {m_variables, m_watch})
        panel->setMarked(m_selected, colors);
    showExpressions();
}

bool MainWindow::setWatched(const QString &path, bool on)
{
    if (!on)
        m_watched.removeAll(path);
    else if (!shown().node(path.toStdString()))
        return false;
    else if (!m_watched.contains(path))
        m_watched << path;
    fillWatch();
    saveDisplay();
    if (on)
        m_watchDock->show();
    return true;
}

void MainWindow::fillWatch()
{
    std::vector<probe::Node> nodes;
    for (const QString &path : m_watched) // one that a rebuild removed may come back later
        if (auto node = shown().node(path.toStdString())) {
            node->label = node->path;
            nodes.push_back(std::move(*node));
        }
    m_watch->setProgram(&shown(), std::move(nodes));
    showMarks();
    m_valueTimer.invalidate();
}

void MainWindow::setHexadecimal(const QString &path, bool on)
{
    // This one alone decides for all that is inside it, and for itself.
    QStringList kept;
    for (const QString &p : m_hexadecimal) {
        const auto within = [](const QString &inner, const QString &outer) {
            return inner.startsWith(outer) &&
                   (inner.size() == outer.size() || inner[outer.size()] == u'.' || inner[outer.size()] == u'[');
        };
        if (!within(p, path) && (on || !within(path, p)))
            kept << p;
    }
    if (on)
        kept << path;
    m_hexadecimal = kept;
    for (auto *panel : {m_variables, m_watch})
        panel->setHexadecimal(m_hexadecimal);
    saveDisplay();
    m_valueTimer.invalidate();
}

void MainWindow::saveDisplay()
{
    QSettings settings;
    for (const auto &[name, list] : {std::pair("watched", &m_watched), std::pair("hexadecimal", &m_hexadecimal)}) {
        auto all = settings.value(QLatin1String(name)).toMap();
        if (list->isEmpty())
            all.remove(shownProgram());
        else
            all[shownProgram()] = *list;
        settings.setValue(QLatin1String(name), all);
    }
}

void MainWindow::updateMemory(bool live)
{
    for (size_t i = 0; i < kMemories; i++) {
        auto *m = m_memories[i];
        auto &refresher = m_sampler.refresher(i);
        m->view()->setLive(live);
        std::vector<uint32_t> words;
        if (live)
            m->view()->addWords(words); // none if it is hidden
        const bool any = !words.empty();
        if (const auto update = refresher.take(); update && any) {
            m->show(*update);
            m_read[TrafficPanel::Memory] += update->bytes;
            words.clear();
            m->view()->addWords(words); // it may know more now
        }
        if (!any)
            m->idle();
        refresher.set(std::move(words), m->rate());
    }
}

// Reads what is in view a few times a second.
void MainWindow::updateValues(const probe::LiveSampler::Status &status)
{
    constexpr int kEveryMs = 200, kTasksEveryMs = 500;
    constexpr uint32_t kVtor = 0xE000ED08, kDhcsr = 0xE000EDF0, kPcsr = 0xE000101C;
    const bool live = status.state == State::Running &&
                      (status.liveReads || status.core == probe::RunControl::State::Halted);
    for (auto *panel : {m_variables, m_watch})
        panel->setLive(live && reads(TrafficPanel::Values));
    // In a bootloader, the RAM of the kernel's tasks may hold anything.
    const bool elsewhere = !m_running.isEmpty() && m_running != m_elfPath;
    m_tasks->setInterruptsKnown(!status.riscv);
    m_tasks->setLive(live && !elsewhere && reads(TrafficPanel::Tasks), status.recorded);
    m_registers->setLive(live && reads(TrafficPanel::Registers));
    if (live)
        m_registers->model()->setRecorded(status.recorded);
    updateMemory(live && reads(TrafficPanel::Memory));
    if (!live) {
        m_fault.clear();
        m_smallReads.clear();
        m_rtt.reset();
        m_rttRead.reset();
        m_rttOut.clear();
        m_rttBusy = false;
        m_rttKept = -1;
        return;
    }
    auto &watcher = m_sampler.watcher();
    if (const auto snapshot = watcher.take()) {
        for (size_t i = 0; i < m_asked.size(); i++)
            m_read[i] += std::exchange(m_asked[i], 0);
        for (auto *panel : {m_variables, m_watch})
            panel->showValues(*snapshot);
        m_registers->showValues(*snapshot);
        checkRtt(*snapshot);
        const auto faults = probe::readFaults(*snapshot);
        m_fault = faults && probe::inFaultHandler(*faults) ? QString::fromStdString(probe::describeFault(*faults)) : m_riscvFault;
        // Not every reset breaks the connection. Reading the flag has cleared it, so pass it on.
        uint8_t debug[4];
        if (snapshot->read(kDhcsr, 4, debug) == probe::Snapshot::Result::Ok && (debug[3] & 2))
            request([](probe::RunControl &c) { c.noteRestart(); });
        const auto word = [&](uint32_t address) -> std::optional<uint32_t> {
            uint8_t b[4];
            if (snapshot->read(address, 4, b) != probe::Snapshot::Result::Ok)
                return std::nullopt;
            return uint32_t(b[0] | b[1] << 8 | b[2] << 16) | uint32_t(b[3]) << 24;
        };
        if (const auto vtor = word(kVtor); vtor && status.core != probe::RunControl::State::Halted)
            checkVectors(*vtor, word(kPcsr).value_or(0));
        checkPlace(word(kPcsr).value_or(0), status);
        if (m_rtos && m_tasksAsked) {
            m_rtos->update(*snapshot);
            m_taskRounds++;
            m_tasks->show(*m_rtos);
            if (m_taskHistory.variables().empty() && m_counted.update(*m_rtos, double(m_countTimer.elapsed()) / 1000))
                m_tasks->setLoad(m_counted.load());
        }
    }
    updateRegisters();
    finishRtt();
    // Tasks are found by way of others, over a few rounds.
    const bool showTasks = m_rtos && m_tasks->isVisible() && !elsewhere && reads(TrafficPanel::Tasks);
    const bool searching = showTasks && m_rtos->started() && !m_rtos->complete() && m_rtos->doubt().empty();
    // A kernel can have a hundred, and each may only lead to the next. But some come and go all the time.
    constexpr int kFastSearches = 200;
    if (!searching)
        m_searches = 0;
    const int every = searching && m_searches < kFastSearches ? 0 : searching || m_rttBusy ? kEveryMs / 4 : kEveryMs;
    if (watcher.busy() || (m_valueTimer.isValid() && m_valueTimer.elapsed() < every))
        return;
    m_searches += searching;
    std::vector<uint32_t> words;
    m_asked = {};
    const auto add = [&](TrafficPanel::Use use, const auto &f) {
        if (!reads(use))
            return;
        const size_t before = words.size();
        f();
        m_asked[use] += uint32_t(4 * (words.size() - before));
    };
    add(TrafficPanel::Values, [&] {
        for (auto *panel : {m_variables, m_watch})
            panel->addWords(words);
    });
    add(TrafficPanel::Registers, [&] { m_registers->addWords(words); });
    add(TrafficPanel::Terminal, [&] { addRttWords(words); });
    add(TrafficPanel::Other, [&] {
        if (status.riscv)
            return;
        probe::addFaultWords(words);
        words.insert(words.end(), {kDhcsr, kPcsr});
        if (!m_others.empty())
            words.push_back(kVtor);
    });
    // Tasks take many more words, so ask for them less often.
    m_tasksAsked = showTasks && (searching || !m_tasksTimer.isValid() || m_tasksTimer.elapsed() >= kTasksEveryMs);
    if (m_tasksAsked) {
        add(TrafficPanel::Tasks, [&] { m_rtos->addWords(words); });
        m_tasksTimer.start();
    }
    watcher.request(std::move(words));
    m_valueTimer.start();
}

const probe::Program &MainWindow::runningProgramData() const
{
    for (const auto &o : m_others)
        if (o->path == m_running)
            return o->program;
    return m_program;
}

uint32_t MainWindow::rttAddress() const { return runningProgramData().rttAddress; }

void MainWindow::updateEvents()
{
    const auto &program = runningProgramData();
    // Goes by the symbols of the recorder. Without its debug information this finds nothing.
    const auto last = program.find("_SYSVIEW_Globals.LastTxTimeStamp"), dropped = program.find("_SYSVIEW_Globals.DropCount");
    const auto status = m_sampler.status();
    const bool on = !m_eventDock->isHidden() || m_scriptEvents, possible = last && program.rttAddress;
    m_sampler.setEvents(on && possible && (reads(TrafficPanel::Events) || m_scriptEvents) ? std::optional(probe::EventSource{program.rttAddress, last->address, dropped ? dropped->address : 0}) : std::nullopt);
    const auto events = m_sampler.pollEvents();
    if (on)
        m_eventLog.add(events);
    if (m_scriptEvents)
        giveEvents(events);
    if (on && possible)
        m_swoEvents = false;
    m_plot->setEvents(on && !m_eventLog.runs().empty() ? &m_eventLog : nullptr);
    if (!on || (m_eventTimer.isValid() && m_eventTimer.elapsed() < 250))
        return;
    m_eventTimer.start();
    nameInterrupts();
    m_eventPanel->show(m_eventLog);
    using S = probe::LiveSampler::Status::Events;
    m_eventPanel->setNote(
        m_elfPath.isEmpty() ? QString()
        : m_swoEvents && status.state == State::Running ? (swoNote(status).isEmpty() ? tr("%L1 interrupts through SWO").arg(m_eventLog.events() / 2) + (m_eventLog.lost() ? tr(", and %L1 times some were lost. A faster SWO would help").arg(status.swoOverflows + status.swoLost) : QString()) : swoNote(status))
        : !possible ? tr("This program does not use SEGGER SystemView, or its SEGGER_SYSVIEW.c was compiled without -g. With SWO (in the Target menu), interrupts can be seen without it.")
        : m_recording && m_eventLog.events() ? tr("%L1 events before the snapshot").arg(m_eventLog.events()) + (m_eventLog.lost() ? tr(", %L1 lost").arg(m_eventLog.lost()) : QString())
        : m_recording || status.recorded ? tr("This snapshot was saved without events.")
        : status.state != State::Running ? (m_eventLog.events() ? tr("%L1 events").arg(m_eventLog.events()) : tr("Not connected."))
        : !status.liveReads ? tr("This connection cannot read while the core runs, which events need.")
        : !reads(TrafficPanel::Events) ? tr("Switched off in Bandwidth.")
        : status.events == S::Failed ? tr("No events: %1").arg(QString::fromStdString(status.eventsError))
        : status.events == S::Waiting ? tr("The firmware has not set up SystemView so far.")
        : status.events == S::Silent ? tr("Asked the firmware to start, but it has not recorded anything yet.")
        : tr("%L1 events").arg(m_eventLog.events()) + (m_eventLog.lost() ? tr(", %L1 lost: the buffer of %L2 bytes is too small for so many").arg(m_eventLog.lost()).arg(status.eventBuffer) : QString()) +
              (status.eventsOtherClock ? tr(". They have a clock of their own, so next to the plots they can be a little off") : QString()));
}

// Interrupts that the firmware gives no name are called after their handlers.
void MainWindow::nameInterrupts()
{
    if (m_handlers) {
        if (m_handlersRead.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return;
        const auto handlers = std::exchange(m_handlers, nullptr);
        try {
            m_handlersRead.get();
        } catch (const std::exception &) {
            return;
        }
        for (const auto &[number, address] : *handlers) {
            const auto key = EventLog::key(EventLog::What::Interrupt, number);
            const QString name = EventLog::handledBy(placeOf(address & ~1u).function);
            m_eventLog.setName(key, name.isEmpty() ? m_eventLog.name(key) : name); // and do not ask again
        }
        return;
    }
    auto numbers = m_eventLog.unnamedInterrupts();
    for (const uint32_t id : m_ran)
        if (isInterrupt(id) && id != kInterrupts && !m_eventLog.named(EventLog::key(EventLog::What::Interrupt, id)) && std::find(numbers.begin(), numbers.end(), id) == numbers.end())
            numbers.push_back(id);
    if (numbers.empty() || m_sampler.status().state != State::Running)
        return;
    const auto handlers = std::make_shared<std::vector<std::pair<uint32_t, uint32_t>>>();
    try {
        m_handlersRead = m_sampler.post([handlers, numbers](probe::Memory &memory, probe::RunControl &) {
            const uint32_t vectors = memory.read32(0xE000ED08);
            handlers->clear();
            for (const uint32_t n : numbers)
                handlers->push_back({n, n < 512 ? memory.read32(vectors + 4 * n) : 0});
        });
        m_handlers = handlers;
    } catch (const std::exception &) { } // it is about to stop
}

void MainWindow::addRttWords(std::vector<uint32_t> &words) const
{
    const uint32_t at = rttAddress();
    if (m_terminalDock->isHidden())
        return;
    if (!at) {
        if (!m_swo.on)
            m_terminal->setNote(tr("This program does not use SEGGER RTT. If it prints to a serial port, choose that above. If it prints through ITM, switch SWO on in the Target menu."));
        return;
    }
    words.push_back(at);
    if (m_rtt && m_rttAt == at && m_terminal->channel() >= 0 && m_terminal->channel() < TerminalPanel::kSwo) {
        const uint32_t written = m_rtt->up[size_t(m_terminal->channel())].written();
        words.insert(words.end(), {written, written + 4});
    }
}

void MainWindow::checkRtt(const probe::Snapshot &snapshot)
{
    const uint32_t at = rttAddress();
    if (m_terminalDock->isHidden() || !at || m_rttRead)
        return;
    if (!reads(TrafficPanel::Terminal)) {
        m_terminal->setNote(tr("Switched off in Bandwidth."));
        m_rttBusy = false;
        return;
    }
    const auto word = [&](uint32_t address) -> std::optional<uint32_t> {
        uint8_t b[4];
        if (snapshot.read(address, 4, b) != probe::Snapshot::Result::Ok)
            return std::nullopt;
        return uint32_t(b[0] | b[1] << 8 | b[2] << 16) | uint32_t(b[3]) << 24;
    };
    const auto magic = word(at);
    if (!magic)
        return;
    if (*magic != probe::kRttMagic) {
        m_rtt.reset();
        m_terminal->setNote(tr("The firmware has not set up RTT so far."));
        return;
    }
    const auto read = std::make_shared<RttRead>();
    const auto post = [&](std::function<void(probe::Memory &)> f) {
        try {
            m_rttReading = m_sampler.post([f = std::move(f)](probe::Memory &m, probe::RunControl &) { f(m); });
            m_rttRead = read;
            const auto now = m_history.empty() ? 0 : m_history.time(m_history.end() - 1);
            m_rttTime = now;
        } catch (const std::exception &) { } // it is about to stop
    };
    if (!m_rtt || m_rttAt != at) {
        m_rttAt = at;
        post([read, at](probe::Memory &m) { read->channels = probe::readRtt(m, at); });
        return;
    }
    const int channel = m_terminal->channel();
    if (channel >= TerminalPanel::kSwo)
        return;
    if (channel < 0) {
        m_terminal->setNote(tr("The firmware has no RTT buffer for output."));
        return;
    }
    // Two readers of one buffer would take each other's data.
    if (m_stream->currentIndex() > 0 && m_stream->currentText() == QStringLiteral("RTT%1").arg(channel)) {
        m_terminal->setNote(tr("This buffer is being plotted as a stream."));
        return;
    }
    const auto &up = m_rtt->up[size_t(channel)];
    if (up.name == "SysView") {
        m_terminal->setNote(tr("This buffer is for events. Open Events to see them."));
        return;
    }
    m_terminal->setNote({});
    if (m_sampler.status().recorded) { // the last of it, once, though it has been shown before
        if (std::exchange(m_rttKept, channel) != channel) {
            m_terminal->clear();
            post([read, up](probe::Memory &m) { read->data = probe::rttKept(m, up); });
        }
        return;
    }
    const auto written = word(up.written()), taken = word(up.written() + 4);
    std::optional<probe::RttBuffer> down;
    for (const auto &b : m_rtt->down)
        if (!down && b.size)
            down = b;
    const bool news = !m_scriptText && written && taken && *written != *taken, send = down && !m_rttOut.isEmpty();
    m_rttBusy = news || send;
    if (!news && !send)
        return;
    post([read, up, news, down, out = send ? m_rttOut : QByteArray()](probe::Memory &m) {
        try {
            if (news) {
                const auto got = probe::rttTake(m, up); // a second try must not lose what the first one took
                read->data.insert(read->data.end(), got.begin(), got.end());
            }
            if (!out.isEmpty() && !read->sent)
                read->sent = probe::rttPut(m, *down, {reinterpret_cast<const uint8_t *>(out.constData()), size_t(out.size())});
        } catch (const probe::RttChanged &) {
            read->changed = true;
        }
    });
}

void MainWindow::finishRtt()
{
    if (!m_rttRead || m_rttReading.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    const auto read = std::exchange(m_rttRead, nullptr);
    try {
        m_rttReading.get();
    } catch (const std::exception &) { // the target was reset, or is gone
        m_rtt.reset();
        return;
    }
    if (read->channels && read->channels != m_rtt) {
        m_rtt = std::move(read->channels);
        m_terminal->setChannels(&*m_rtt);
    }
    m_read[TrafficPanel::Terminal] += read->data.size();
    if (!read->data.empty())
        m_terminal->append(read->data, m_rttTime);
    m_rttOut.remove(0, qsizetype(read->sent));
    if (read->changed)
        m_rtt.reset();
}

void MainWindow::sendRtt(const QByteArray &bytes)
{
    if (refuseInSnapshot())
        return;
    if (m_sampler.status().state != State::Running) {
        statusBar()->showMessage(tr("Nothing is connected to send that to."), 5000);
        return;
    }
    if (m_rttOut.size() + bytes.size() > 4096) {
        statusBar()->showMessage(tr("The firmware is not reading its input, so that was not sent."), 8000);
        return;
    }
    m_rttOut += bytes;
    m_rttBusy = true;
}

uint32_t MainWindow::addressOf(const QString &expression)
{
    // A name or a number, and possibly something to add.
    static const QRegularExpression form(QStringLiteral("^&?\\s*(.+?)\\s*(?:([+-])\\s*(0x[0-9a-fA-F]+|\\d+))?$"));
    const auto m = form.match(expression);
    const QString name = m.captured(1);
    bool ok = false;
    uint32_t address = name.toUInt(&ok, 0);
    if (!ok) {
        const auto node = shown().node(name.toStdString());
        if (!node)
            throw std::runtime_error(tr("%1 is neither an address nor a variable").arg(expression).toStdString());
        probe::Node there = *node;
        if (there.via) // it takes reading the pointers to tell
            m_sampler.call([&](probe::Memory &memory, probe::RunControl &) { probe::place(shown(), there, memory); });
        if (!there.placed())
            throw std::runtime_error(tr("the pointer to %1 does not lead anywhere").arg(name).toStdString());
        address = there.address;
    }
    const uint32_t offset = m.captured(3).toUInt(nullptr, 0);
    return m.captured(2) == QLatin1String("-") ? address - offset : address + offset;
}

void MainWindow::showMemory(const QString &expression)
{
    const size_t i = m_memoryDocks[m_memoryUsed]->isHidden() ? 0 : m_memoryUsed;
    m_memoryDocks[i]->show();
    m_memoryDocks[i]->raise();
    m_memories[i]->open(expression);
}

void MainWindow::writeValue(const probe::Edit &edit)
{
    if (refuseInSnapshot())
        return;
    try {
        m_requests.push_back(m_sampler.post([edit](probe::Memory &m, probe::RunControl &) { probe::write(m, edit); }));
        for (size_t i = 0; i < kMemories; i++) // after that, or they would still get the old value
            m_requests.push_back(m_sampler.post([this, i](probe::Memory &, probe::RunControl &) { m_sampler.refresher(i).again(); }));
    } catch (const std::exception &e) {
        statusBar()->showMessage(QString::fromLocal8Bit(e.what()), 8000);
    }
    m_sampler.watcher().clear(); // that round may have read the old value
    m_valueTimer.invalidate();
}

void MainWindow::changeEvent(QEvent *event)
{
    QMainWindow::changeEvent(event);
    if (event->type() == QEvent::PaletteChange)
        showMarks();
}

void MainWindow::askExport(bool visibleOnly)
{
    // Fix the range now: sampling goes on while the dialog is open.
    const double end = m_plot->viewEnd();
    const double from = visibleOnly ? end - m_plot->span() : 0, to = visibleOnly ? end : 1e12;

    QSettings settings;
    const QString folder = settings.value(QStringLiteral("exportFolder"), QDir::homePath()).toString();
    const QString name = QStringLiteral("%1-%2.csv").arg(QFileInfo(m_elfPath).completeBaseName(),
                             QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")));
    QFileDialog dialog(this, tr("Export samples"), folder, tr("CSV files (*.csv);;All files (*)"));
    dialog.setAcceptMode(QFileDialog::AcceptSave);
    dialog.setDefaultSuffix(QStringLiteral("csv"));
    dialog.selectFile(name);
    if (dialog.exec() != QDialog::Accepted || dialog.selectedFiles().isEmpty())
        return;
    const QString path = dialog.selectedFiles().first();
    settings.setValue(QStringLiteral("exportFolder"), QFileInfo(path).absolutePath());
    QString error;
    if (!exportCsv(path, from, to, &error)) {
        m_log->add(tr("Could not write %1: %2").arg(path, error), true);
        QMessageBox::warning(this, tr("Cannot export"), tr("Could not write %1: %2").arg(path, error));
    }
}

bool MainWindow::exportCsv(const QString &path, double from, double to, QString *error)
{
    const auto holds = [](const History &h) { return !h.empty() && !h.variables().empty(); };
    struct Part { const History *history; QString path; };
    std::vector<Part> parts;
    if (holds(m_history))
        parts.push_back({&m_history, path});
    if (holds(m_streamHistory)) {
        const QFileInfo info(path);
        const QString suffix = info.suffix().isEmpty() ? QString() : QLatin1Char('.') + info.suffix();
        parts.push_back({&m_streamHistory, parts.empty() ? path : info.path() + QLatin1Char('/') +
                                           info.completeBaseName() + QStringLiteral("-stream") + suffix});
    }
    for (size_t i = 0; i < m_writes.size(); i++)
        if (holds(m_writes[i])) {
            const QFileInfo info(path);
            const QString suffix = info.suffix().isEmpty() ? QString() : QLatin1Char('.') + info.suffix();
            parts.push_back({&m_writes[i], parts.empty() ? path : info.path() + QLatin1Char('/') + info.completeBaseName() + QStringLiteral("-writes-%1").arg(i + 1) + suffix});
        }

    QStringList saved;
    bool ok = true;
    QApplication::setOverrideCursor(Qt::WaitCursor);
    for (const auto &[history, file] : parts) {
        const uint64_t begin = history->find(from);
        uint64_t end = history->find(to);
        if (end < history->end() && history->time(end) <= to)
            end++;
        QSaveFile out(file); // replaces an existing file only once everything is written
        ok = out.open(QIODevice::WriteOnly) && writeCsv(*history, begin, end, out) && out.commit();
        if (!ok) {
            if (error)
                *error = out.errorString();
            break;
        }
        saved << tr("%L1 samples to %2").arg(end - begin).arg(QDir::toNativeSeparators(file));
    }
    QApplication::restoreOverrideCursor();
    if (ok)
        statusBar()->showMessage(tr("Saved %1").arg(saved.join(tr(" and "))), 5000);
    return ok;
}

void MainWindow::start(bool pinReset)
{
    if (m_elfPath.isEmpty()) {
        statusBar()->showMessage(tr("Open the firmware's ELF first."), 5000);
        return;
    }
    if (!leaveCopy())
        return;
    probe::LiveSampler::Config config;
    config.endpoint.kind = probe::Endpoint::Kind(m_kind->currentData().toInt());
    config.endpoint.swdHz = m_clock->currentData().toUInt();
    config.endpoint.pinReset = pinReset;
    if (config.endpoint.kind != probe::Endpoint::Kind::GdbServer) {
        config.endpoint.serial = m_probe->id();
        config.endpoint.core = m_core->currentData().toUInt();
    }
    if (config.endpoint.kind == probe::Endpoint::Kind::GdbServer) {
        const QString address = m_address->text().trimmed();
        const qsizetype colon = address.lastIndexOf(QLatin1Char(':'));
        bool ok = false;
        config.endpoint.port = address.mid(colon + 1).toUShort(&ok);
        if (colon > 0)
            config.endpoint.host = address.left(colon).toStdString();
        if (!ok || config.endpoint.port == 0) {
            statusBar()->showMessage(tr("Give the GDB server's address as HOST:PORT, such as localhost:3333."), 5000);
            return;
        }
    }
    config.catchResets = m_catchResets->isChecked();
    begin(std::move(config));
}

void MainWindow::begin(probe::LiveSampler::Config config)
{
    leaveRecording();
    if (m_rtos)
        m_rtos->clear();
    m_tasksTimer.invalidate();
    m_stuckAt.clear();
    m_unlockTold = false;
    m_registerWritten.reset();
    config.codeAddress = m_program.codeAddress;
    config.code = m_program.code;
    config.spots = m_program.spots;
    config.entry = firstEntry();
    for (const auto &o : m_others)
        config.others.push_back({o->program.codeAddress, o->program.code, o->program.spots});
    m_history.clear();
    m_taskHistory.clear();
    m_codeHistory.clear();
    m_profile.clear();
    m_streamHistory.clear();
    for (auto &h : m_writes)
        h.clear();
    m_partTold = false;
    m_eventLog.clear();
    m_eventPanel->clear();
    m_plot->setResets({});
    m_clearedAt = -1;
    m_plot->setMarkers({});
    m_plot->setPaused(false);
    m_counted.clear();
    m_strays = 0;
    m_tasks->setLoad({});
    m_countTimer.start();
    m_rate = 0;
    m_polled = m_rateFrom = 0;
    m_thinner = Thinner(plotRate()); // time starts over
    m_attachTried = false;
    m_sampler.start(std::move(config));
    m_timer.start();
    tick();
}

void MainWindow::setEndpoint(probe::Endpoint::Kind kind, const QString &address)
{
    m_kind->setCurrentIndex(m_kind->findData(int(kind)));
    if (!address.isEmpty())
        m_address->setText(address);
    showEndpoint();
}

void MainWindow::showEndpoint()
{
    const bool server = m_kind->currentData().toInt() == int(probe::Endpoint::Kind::GdbServer);
    m_addressAction->setVisible(server);
    m_probeAction->setVisible(!server);
    if (!server)
        m_probe->setKind(probe::Endpoint::Kind(m_kind->currentData().toInt()));
    m_clockAction->setVisible(!server); // that is up to the server
    m_coreAction->setVisible(!server);  // that has a port for each
    m_clockLabel->setVisible(!server);
}

void MainWindow::describeToGdb()
{
    if (!m_gdb)
        return;
    auto target = std::make_shared<probe::GdbServer::Target>();
    if (m_rtos)
        target->program = m_program;
    // Only for a chip that was chosen for this program, as the last one can be another.
    if (QSettings().value(QStringLiteral("chips")).toMap().contains(m_elfPath))
        try {
            // What GDB would load is what the ELF describes, which is not what goes into the flash of an Espressif chip.
            if (const auto c = chip(); c && !probe::needsEspImage(probe::readImage(m_elfPath.toStdString())))
                target->flash = flashAlgorithms(*c);
        } catch (const std::exception &e) {
            m_log->add(tr("GDB cannot program the flash: %1").arg(QString::fromLocal8Bit(e.what())), true);
        }
    m_gdb->setTarget(std::move(target));
}

uint16_t MainWindow::serveGdb(bool on, uint16_t port)
{
    if (!on) {
        m_gdb.reset();
    } else if (!m_gdb) {
        try {
            m_gdb = std::make_unique<probe::GdbServer>(m_sampler, port);
            describeToGdb();
            statusBar()->showMessage(tr("In GDB: target remote :%1").arg(m_gdb->port()), 10000);
        } catch (const std::exception &e) {
            statusBar()->showMessage(tr("No GDB server: %1").arg(QString::fromLocal8Bit(e.what())), 8000);
        }
    }
    const QSignalBlocker block(m_serve);
    m_serve->setChecked(m_gdb != nullptr);
    m_serve->setToolTip(m_gdb ? tr("Listening. In GDB: target remote :%1").arg(m_gdb->port())
                              : tr("Let GDB, or a front end for it, debug through this connection while plots go on"));
    return m_gdb ? m_gdb->port() : 0;
}

void MainWindow::request(std::function<void(probe::RunControl &)> f)
{
    m_requests.push_back(m_sampler.post([f = std::move(f)](probe::Memory &, probe::RunControl &core) { f(core); }));
}

void MainWindow::showSource(bool on)
{
    if (!on && m_debugger->gdb().attached()) { // GDB is in charge, so do not pull it away
        statusBar()->showMessage(tr("Press Disconnect first: the source debugger is connected."), 5000);
        const QSignalBlocker block(m_sourceAction);
        m_sourceAction->setChecked(true);
        return;
    }
    {
        const QSignalBlocker block(m_sourceAction);
        m_sourceAction->setChecked(on);
    }
    if (on != m_area->sourceOn()) // or leave those closed that the user has closed
        for (auto *d : m_sourceDocks)
            d->setVisible(on);
    m_area->setSourceOn(on);
    if (on)
        m_area->showSource(true);
    updateGdb();
    showStatus(m_sampler.status());
}

void MainWindow::updateGdb()
{
    // While GDB is in charge of the core it stays, whatever is shown.
    m_debugger->setEnabled(m_sourceAction->isChecked() || !m_breaksDock->isHidden() || !m_cpuDock->isHidden() || !m_disassemblyDock->isHidden() || m_debugger->gdb().attached());
    m_attachTried = false;
}

// Asks the chip how many breakpoints it has room for.
void MainWindow::readLimits(const probe::LiveSampler::Status &status)
{
    if (status.state != State::Running) {
        if (m_limits)
            m_debugger->breakpointPanel()->setLimits({});
        m_limits.reset();
        m_limitsRead = {};
        return;
    }
    if (!m_limits && m_debugger->gdb().attached()) {
        m_limits = std::make_shared<BreakpointPanel::Limits>();
        try {
            m_limitsRead = m_sampler.post([limits = m_limits](probe::Memory &m, probe::RunControl &c) {
                if (c.riscv()) {
                    *limits = {int(c.breakpoints()), int(c.watchpoints())};
                    return;
                }
                const uint32_t fp = m.read32(0xE0002000), dwt = m.read32(0xE0001000); // FP_CTRL, DWT_CTRL
                *limits = {int((fp >> 4 & 0xF) | (fp >> 8 & 0x70)), int(dwt >> 28)};
            });
        } catch (const std::exception &) { // it is about to stop
        }
    }
    if (m_limitsRead.valid() && m_limitsRead.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            m_limitsRead.get();
            m_debugger->breakpointPanel()->setLimits(*m_limits);
        } catch (const std::exception &) { // a GDB server that does not let us look
        }
    }
}

bool MainWindow::attachDebugger(bool thenContinue)
{
    if (m_sampler.status().core == probe::RunControl::State::Held) // it can be once the core has started
        return false;
    m_attachTried = true;
    if (m_debugger->gdb().state() != GdbSession::State::Offline || m_sampler.status().state != State::Running)
        return false;
    if (m_scripted) {
        statusBar()->showMessage(tr("Breakpoints and stepping by line wait until the script has ended."), 8000);
        return false;
    }
    if (m_gdb && m_gdb->connected()) {
        statusBar()->showMessage(tr("Another GDB is connected through Serve GDB. Disconnect it first."), 8000);
        return false;
    }
    serveGdb(false); // two of them would get in each other's way
    try {
        m_ownGdb = std::make_unique<probe::GdbServer>(m_sampler, 0);
        m_ownGdb->catchFaults(m_catchFaults->isChecked());
        if (const auto current = m_rtos ? m_rtos->current() : std::nullopt) { // so that it steps in the same task
            auto target = std::make_shared<probe::GdbServer::Target>();
            target->currentTask = current->address;
            m_ownGdb->setTarget(std::move(target));
        }
    } catch (const std::exception &e) {
        statusBar()->showMessage(QString::fromLocal8Bit(e.what()), 8000);
        return false;
    }
    m_debugger->gdb().connectTarget(m_ownGdb->port(), thenContinue, m_sampler.status().core == probe::RunControl::State::Halted &&
                                                                              m_sampler.status().haltReason == probe::RunControl::Reason::Fault);
    return true;
}

void MainWindow::resetTarget(bool halt)
{
    if (refuseInSnapshot())
        return;
    if (m_debugger->gdb().attached() && otherCore()) {
        // This core is gone until another one starts it, which GDB would not understand. It is attached again then.
        m_ownGdb.reset();
        m_debugger->gdb().disconnected();
        m_attachTried = false;
    }
    if (m_debugger->gdb().attached())
        m_debugger->gdb().reset(halt);
    else
        request([halt](probe::RunControl &c) { c.reset(halt); });
}

bool MainWindow::otherCore() const
{
    return m_kind->currentData().toInt() != int(probe::Endpoint::Kind::GdbServer) && m_core->currentData().toInt() > 0;
}

void MainWindow::toggleHalt()
{
    auto &gdb = m_debugger->gdb();
    if (refuseInSnapshot())
        return;
    if (gdb.state() == GdbSession::State::Halted)
        return gdb.resume();
    if (gdb.state() == GdbSession::State::Running)
        return gdb.interrupt();
    if (m_sampler.status().core == probe::RunControl::State::Held) {
        request([](probe::RunControl &c) { c.halt(); });
        statusBar()->showMessage(tr("It will halt at its first instruction, once another core starts it."), 8000);
        return;
    }
    const bool halted = m_sampler.status().core == probe::RunControl::State::Halted;
    if (!halted && gdb.state() == GdbSession::State::Offline && attachDebugger(false))
        return;
    if (m_sampler.status().core == probe::RunControl::State::Halted)
        request([](probe::RunControl &c) { c.resume(); });
    else
        request([](probe::RunControl &c) { c.halt(); });
}

QString MainWindow::faultText() const
{
    const auto &gdb = m_debugger->gdb();
    const QString what = m_fault.isEmpty() ? tr("fault") : tr("fault: %1").arg(m_fault);
    if (gdb.state() == GdbSession::State::Halted && gdb.shownTask().isEmpty() && gdb.currentFrame() > 0 && size_t(gdb.currentFrame()) < gdb.frames().size()) {
        const auto &f = gdb.frames()[size_t(gdb.currentFrame())];
        return tr("%1, at %2 (%3:%4)").arg(what, f.function, QFileInfo(f.file).fileName()).arg(f.line);
    }
    return tr("%1, stopped at %2").arg(what, m_place);
}

QString MainWindow::haltText(const probe::LiveSampler::Status &status)
{
    using Reason = probe::RunControl::Reason;
    if (m_placePc != status.pc) {
        m_placePc = status.pc;
        m_place = QStringLiteral("0x%1").arg(status.pc, 8, 16, QLatin1Char('0'));
        const auto *lines = m_outside ? nullptr : linesOfCore();
        if (const auto at = lines ? lines->find(status.pc) : probe::SourceLines::Place(); at.line > 0)
            m_place = QStringLiteral("%1 (%2:%3)").arg(at.function.empty() ? m_place : QString::fromStdString(at.function),
                                                       PathMap::fileName(QString::fromStdString(at.file))).arg(at.line);
        if (m_outside)
            m_place = m_others.empty() ? tr("%1, which is not in %2. Is it a bootloader? Add its ELF next to Open ELF").arg(m_place, nameOf(m_elfPath))
                                       : tr("%1, which is in none of the programs").arg(m_place);
        else if (!m_others.empty() && !m_running.isEmpty())
            m_place = tr("%1 in %2").arg(m_place, nameOf(m_running));
    }
    if (m_debugger->gdb().state() == GdbSession::State::Halted) { // it knows why it stopped the core
        const QString &reason = m_debugger->gdb().stopReason(), &detail = m_debugger->gdb().stopDetail();
        if (m_debugger->gdb().faulted())
            return faultText();
        if (status.haltReason == Reason::Reset)
            return tr("the target was reset, stopped at %1").arg(m_place);
        if (!detail.isEmpty())
            return tr("%1, at %2").arg(detail, m_place);
        if (reason == QLatin1String("breakpoint-hit") || (status.haltReason == Reason::Breakpoint && !m_debugger->gdb().stopBreakpoint() &&
                                                          reason == QLatin1String("signal-received")))
            return tr("breakpoint at %1").arg(m_place);
        if (reason.contains(QLatin1String("watchpoint")))
            return tr("watchpoint, at %1").arg(m_place);
        return m_fault.isEmpty() ? tr("halted at %1").arg(m_place) : tr("halted at %1, in a fault handler: %2").arg(m_place, m_fault);
    }
    switch (status.haltReason) {
    case Reason::Breakpoint: return tr("breakpoint at %1").arg(m_place);
    case Reason::Watchpoint: return tr("watchpoint, at %1").arg(m_place);
    case Reason::Fault: return faultText();
    case Reason::Reset: return tr("the target was reset, stopped at %1").arg(m_place);
    default: return m_fault.isEmpty() ? tr("halted at %1").arg(m_place) : tr("halted at %1, in a fault handler: %2").arg(m_place, m_fault);
    }
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    const auto status = m_sampler.status();
    if (status.core == probe::RunControl::State::Halted && !askStop())
        event->ignore();
    else
        QMainWindow::closeEvent(event);
}

bool MainWindow::askStop()
{
    const auto status = m_sampler.status();
    if (status.state != State::Running || status.recorded || status.core != probe::RunControl::State::Halted || m_programming || m_capturing) {
        stop();
        return true;
    }
    const QString known = QSettings().value(QStringLiteral("whenHalted")).toString();
    bool leave = known == QLatin1String("leave");
    if (!leave && known != QLatin1String("run")) {
        QMessageBox box(QMessageBox::Question, tr("The core is halted"), tr("The core is halted. What should happen to it when bmdebug disconnects?"), QMessageBox::NoButton, this);
        box.setObjectName(QStringLiteral("whenHalted"));
        QString more = tr("If it runs, the program goes on from where it is now, without a reset. Breakpoints are taken out of the chip either way.");
        if (m_kind->currentData().toInt() == int(probe::Endpoint::Kind::GdbServer))
            more += QStringLiteral("\n\n") + tr("This is a connection through another GDB server, which may let it run by itself.");
        box.setInformativeText(more);
        auto *run = box.addButton(tr("Let it run"), QMessageBox::AcceptRole);
        auto *halted = box.addButton(tr("Leave it halted"), QMessageBox::AcceptRole);
        box.addButton(QMessageBox::Cancel);
        box.setDefaultButton(halted); // nothing starts to move because of an Enter too many
        auto *always = new QCheckBox(tr("Do this from now on, without asking"));
        box.setCheckBox(always);
        box.exec();
        const auto *clicked = box.clickedButton();
        if (clicked != run && clicked != halted)
            return false;
        leave = clicked == halted;
        if (always->isChecked())
            QSettings().setValue(QStringLiteral("whenHalted"), leave ? QStringLiteral("leave") : QStringLiteral("run"));
    }
    stop(leave);
    statusBar()->showMessage(leave ? tr("Disconnected. The core was left halted.") : tr("Disconnected. The core runs."), 8000);
    return true;
}

void MainWindow::stop(bool leaveHalted)
{
    if (m_programming) // the sampler waits for it to end
        m_programming->progress.cancel = true;
    if (m_capturing)
        m_capturing->progress.cancel = true;
    // Ending the server removes the breakpoints from the chip, and lets the core run unless told not to.
    if (m_ownGdb && leaveHalted)
        m_ownGdb->leaveHalted();
    m_ownGdb.reset();
    m_debugger->gdb().disconnected();
    m_sampler.stop(leaveHalted);
    tick(); // collect the last samples
    updateGdb();
}

void MainWindow::setTrigger(const std::optional<Trigger::Setup> &setup)
{
    m_noTrigger->setEnabled(setup.has_value());
    m_plot->setTrigger(setup);
    m_trigger.reset();
    if (!setup)
        return;
    m_trigger = std::make_unique<Trigger>(*setup);
    m_plot->setPaused(false);
}

void MainWindow::updateTrigger()
{
    if (!m_trigger || m_recording)
        return;
    for (const auto &lane : lanesOf(plottedHistories())) {
        if (!(lane.variable() == m_trigger->setup().variable))
            continue;
        if (const auto at = m_trigger->look(*lane.history, lane.column, m_plot->span() / 2)) {
            m_triggering = true;
            m_plot->showTime(*at);
            m_triggering = false;
            m_plot->setTrigger(m_trigger->setup(), at);
            const QString what = tr("%1 crossed %2 at %3 s.").arg(QString::fromStdString(lane.variable().name)).arg(m_trigger->setup().level).arg(*at, 0, 'f', 6);
            statusBar()->showMessage(m_trigger->armed() ? what : what + QLatin1Char(' ') + tr("Unfreeze the view (F6) to wait for the next time."), 8000);
        }
        return;
    }
}

void MainWindow::askTrigger(size_t lane)
{
    const auto lanes = lanesOf(plottedHistories());
    if (lane >= lanes.size())
        return;
    Trigger::Setup setup;
    if (m_trigger && m_trigger->setup().variable == lanes[lane].variable()) {
        setup = m_trigger->setup();
    } else {
        setup.variable = lanes[lane].variable();
        const auto s = statistics(*lanes[lane].history, lanes[lane].column, m_plot->viewEnd() - m_plot->span(), m_plot->viewEnd());
        if (s.samples)
            setup.level = (s.least + s.most) / 2;
    }
    QDialog dialog(this);
    dialog.setWindowTitle(tr("Trigger"));
    auto *edge = new QComboBox;
    edge->addItems({tr("rises to"), tr("falls to"), tr("rises or falls to")});
    edge->setCurrentIndex(int(setup.edge));
    auto *level = new QLineEdit(QString::number(setup.level, 'g', 6));
    auto *validator = new QDoubleValidator(level);
    validator->setLocale(QLocale::c());
    level->setValidator(validator);
    auto *repeat = new QComboBox;
    repeat->addItems({tr("once, and hold the plot there"), tr("each time, and show the latest")});
    repeat->setCurrentIndex(setup.repeat);
    auto *note = new QLabel(tr("Only what is sampled counts, so something shorter than the time between two samples can be missed."));
    note->setWordWrap(true);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    const auto check = [=] { buttons->button(QDialogButtonBox::Ok)->setEnabled(level->hasAcceptableInput()); };
    connect(level, &QLineEdit::textChanged, &dialog, check);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    auto *form = new QFormLayout(&dialog);
    form->addRow(tr("When %1").arg(QString::fromStdString(setup.variable.name)), edge);
    form->addRow(tr("Level"), level);
    form->addRow(tr("Trigger"), repeat);
    form->addRow(note);
    form->addRow(buttons);
    level->selectAll();
    level->setFocus();
    if (dialog.exec() != QDialog::Accepted)
        return;
    setup.edge = Trigger::Edge(edge->currentIndex());
    setup.level = level->text().toDouble();
    setup.repeat = repeat->currentIndex() == 1;
    setTrigger(setup);
}

void MainWindow::clearPlot()
{
    if (m_recording) // the plot is all there is of it
        return;
    collectSamples();
    if (const auto range = m_plot->recorded())
        m_clearedAt = range->second;
    for (auto *h : {&m_history, &m_streamHistory, &m_taskHistory})
        h->clear();
    for (auto &h : m_writes)
        h.clear();
    m_eventLog.forgetBefore(m_eventLog.end());
    m_rateFrom = m_polled;
    m_rateTimer.restart();
    m_ran.clear();
    m_tasks->setLoad({});
    m_plot->setResets({});
    m_plot->setMarkers({});
    m_plot->setPaused(false);
    m_plot->update();
    showStatus(m_sampler.status());
    statusBar()->showMessage(tr("The plot starts over from here."), 3000);
}

void MainWindow::collectSamples()
{
    for (auto &batch : m_sampler.poll()) {
        giveSamples(batch);
        blankOthers(batch);
        if (m_taskHistory.variables().empty()) {
            m_taskHistory.append(*batch.variables, batch.rows);
        } else {
            auto rows = batch.rows; // the variable may be plotted too
            // The register is of the core that we are connected to.
            const auto &tasks = m_taskHistory.variables();
            markInterrupts(*batch.variables, rows, tasks[tasks.size() > 1 ? std::min<size_t>(m_sampler.core(), tasks.size() - 1) : 0], kActive);
            m_taskHistory.append(*batch.variables, rows);
        }
        if (!m_swoProfile)
            m_codeHistory.append(*batch.variables, batch.rows);
        auto variables = *batch.variables;
        addResults(m_expressions, variables, batch.rows);
        m_polled += batch.rows.size() / (variables.size() + 1);
        m_thinner.thin(batch.rows, variables.size() + 1);
        m_history.append(variables, batch.rows);
    }
}

// What is between the markers, or else all that the plot shows.
void MainWindow::refreshXy(bool force)
{
    const double end = m_plot->viewEnd();
    const auto between = m_plot->markers();
    m_xy->refresh(between ? std::min(between->first, between->second) : end - m_plot->span(), between ? std::max(between->first, between->second) : end, force);
}

void MainWindow::setPlotRate(double perSecond)
{
    const auto all = m_plotRates->actions();
    const auto it = std::find_if(all.begin(), all.end(), [&](const auto *a) { return a->data().toDouble() == perSecond; });
    (it == all.end() ? all.first() : *it)->setChecked(true);
    m_plotRate = m_plotRates->checkedAction()->data().toDouble();
    fitKept();
    QSettings().setValue(QStringLiteral("plotRate"), plotRate());
}

void MainWindow::fitKept()
{
    if (const double rate = samplesToKeep(m_plotRate, m_rate, m_plot->span()); rate != m_thinner.rate())
        m_thinner = Thinner(rate);
}

void MainWindow::tick()
{
    const auto status = m_sampler.status(); // before poll(), so nothing sent by then is missed
    if (status.state == State::Running && std::exchange(m_riscv, status.riscv) != status.riscv && m_ownGdb) { // that is for the other cores
        m_ownGdb.reset();
        m_debugger->gdb().disconnected();
    }
    collectSamples();
    if (m_stream->currentIndex() > 0)
        for (auto &batch : m_sampler.pollStream()) {
            setStreamChannels(*batch.variables);
            auto variables = *batch.variables;
            addResults(m_streamExpressions, variables, batch.rows);
            m_streamHistory.append(variables, batch.rows);
        }
    while (!m_requests.empty() && m_requests.front().wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            m_requests.front().get();
        } catch (const std::exception &e) {
            statusBar()->showMessage(tr("That did not work: %1").arg(QString::fromLocal8Bit(e.what())), 8000);
        }
        m_requests.pop_front();
    }
    if (!m_polled || m_recording) {
        m_rateTimer.start(); // do not count the time it takes to connect
    } else if (m_rateTimer.elapsed() >= 500) {
        m_rate = double(m_polled - m_rateFrom) * 1000 / double(m_rateTimer.restart());
        fitKept();
        m_rateFrom = m_polled;
    }
    if (status.state == State::Stopped || status.state == State::Failed) {
        m_timer.stop();
        if (status.stuck)
            busStuck();
        m_ownGdb.reset();
        m_debugger->gdb().disconnected();
    }
    if (status.unlocked && !std::exchange(m_unlockTold, true))
        statusBar()->showMessage(tr("The chip kept debuggers out, probably as it has no valid program in flash. It was reset to get in"), 15000);
    followCore(status);
    if (m_hover && m_hover())
        m_hover = {};
    const bool programming = bool(m_programming);
    checkProgramming();
    checkCapture();
    // The source debugger connects by itself only if there is something for it to show or do.
    const bool halted = status.core == probe::RunControl::State::Halted;
    if (status.state == State::Running && !m_programming && !m_attachTried && !m_scripted && !(m_gdb && m_gdb->connected()) &&
        m_debugger->gdb().state() == GdbSession::State::Offline && (halted || m_debugger->hasBreakpoints()))
        attachDebugger(!halted);
    if (!m_plot->paused())
        m_plot->update();
    m_spectrum->refresh(m_plot->viewEnd(), !m_timer.isActive());
    refreshXy(!m_timer.isActive());
    updateValues(status);
    updateFault(status);
    updateTrigger();
    updateLoad();
    updateSwo(status);
    updateProfile();
    updateEvents();
    updateTraffic(status);
    readLimits(status);
    showStatus(programming && !m_programming ? m_sampler.status() : status); // or it still has the old program's mismatch
}

std::optional<probe::Node> MainWindow::globalNamed(const std::string &expression) const
{
    if (auto node = shown().node(expression))
        return node;
    // A static variable in a function has that in its name. Only if there is no doubt about it.
    const std::string base = expression.substr(0, expression.find_first_of(".[-")), ending = "::" + base;
    const probe::Node *found = nullptr;
    for (const auto &v : shown().variables)
        if (v.path.ends_with(ending) && std::exchange(found, &v))
            return std::nullopt;
    return found ? shown().node(found->path + expression.substr(base.size())) : std::nullopt;
}

void MainWindow::showValueAt(SourceEdit *edit, const QString &expression, const QPoint &pos)
{
    const auto show = [edit = QPointer(edit), expression, pos](const QString &value, const QString &type) {
        if (edit)
            QToolTip::showText(pos, QStringLiteral("%1 = %2").arg(expression, value.left(500)) + (type.isEmpty() ? QString() : QLatin1Char('\n') + type), edit);
    };
    auto node = globalNamed(expression.toStdString());
    const auto typeOf = [this](const probe::Node &n) { return QString::fromStdString(shown().types[size_t(n.type)].name); };
    auto &gdb = m_debugger->gdb();
    // GDB knows local variables too, but of several programs it may take the wrong one's globals.
    const QString base = expression.section(QRegularExpression(QStringLiteral("[^\\w]")), 0, 0);
    const bool local = std::any_of(gdb.locals().begin(), gdb.locals().end(), [&](const auto &v) { return v.name == base; });
    if (gdb.state() == GdbSession::State::Halted && (m_others.empty() || local || !node)) {
        QString type = node ? typeOf(*node) : QString();
        for (const auto &v : gdb.locals())
            if (v.name == expression)
                type = v.type;
        gdb.evaluate(expression, [show, type](const QString &value) { show(value, type); });
        return;
    }
    QToolTip::hideText();
    const auto status = m_sampler.status();
    if (!node || status.state != State::Running || m_programming || (!status.liveReads && status.core != probe::RunControl::State::Halted))
        return;
    if (node->via)
        try {
            m_sampler.call([&](probe::Memory &m, probe::RunControl &) { probe::place(shown(), *node, m); });
        } catch (const std::exception &) {
            return;
        }
    // A struct or array shows what is directly in it.
    std::vector<probe::Node> parts{*node};
    const uint32_t count = shown().childCount(*node), most = std::min(count, 12u);
    for (uint32_t i = 0; i < most; i++)
        parts.push_back(shown().child(*node, i));
    std::vector<uint32_t> words;
    for (const auto &p : parts)
        probe::addWords(shown(), p, 0, words);
    std::sort(words.begin(), words.end());
    words.erase(std::unique(words.begin(), words.end()), words.end());
    if (words.size() > 256)
        return;
    struct Hover {
        std::vector<uint32_t> values;
        std::vector<bool> ok;
    };
    auto result = std::make_shared<Hover>();
    auto future = std::make_shared<std::future<void>>(m_sampler.post([words, result](probe::Memory &memory, probe::RunControl &) {
        for (const uint32_t w : words) {
            try {
                result->values.push_back(memory.read32(w));
                result->ok.push_back(true);
            } catch (const std::exception &) {
                memory.clearErrors();
                result->values.push_back(0);
                result->ok.push_back(false);
            }
        }
    }));
    m_hover = [this, future, result, words, parts, show, count, type = typeOf(*node), hex = m_variables->model()->isHexadecimal(QString::fromStdString(node->path))] {
        if (future->wait_for(std::chrono::seconds(0)) != std::future_status::ready)
            return false;
        try {
            future->get();
        } catch (const std::exception &) { // the connection ended meanwhile
            return true;
        }
        const probe::Snapshot snapshot(words, result->values, result->ok);
        const auto text = [&](const probe::Node &n) {
            const auto v = probe::formatValue(shown(), n, snapshot, hex);
            return v.state == probe::Formatted::State::Unreadable ? tr("unreadable") : v.state == probe::Formatted::State::Inactive ? QStringLiteral("–")
                   : v.text.empty() ? QStringLiteral("{…}") : QString::fromStdString(v.text);
        };
        QString all = text(parts[0]);
        for (size_t i = 1; i < parts.size(); i++)
            all += QStringLiteral("\n    %1 = %2").arg(QString::fromStdString(parts[i].label), text(parts[i]));
        if (count > parts.size() - 1)
            all += tr("\n    … and %L1 more").arg(count - (parts.size() - 1));
        show(all, m_others.empty() ? type : QStringLiteral("%1  ·  %2").arg(type, nameOf(shownProgram())));
        return true;
    };
}

std::optional<Chip> MainWindow::chip() const
{
    const QSettings settings;
    const auto all = settings.value(QStringLiteral("chips")).toMap();
    const QStringList c = all.value(m_elfPath, settings.value(QStringLiteral("lastChip"))).toStringList();
    return c.size() == 3 && QFileInfo::exists(c[2]) ? std::optional(Chip{c[0], c[1], c[2]}) : std::nullopt;
}

void MainWindow::setChip(const Chip &chip)
{
    QSettings settings;
    const QStringList value{chip.name, chip.vendor, chip.pack};
    auto all = settings.value(QStringLiteral("chips")).toMap();
    all[m_elfPath] = value;
    settings.setValue(QStringLiteral("chips"), all);
    settings.setValue(QStringLiteral("lastChip"), value);
    loadRegisters();
    describeToGdb();
}

void MainWindow::loadRegisters()
{
    if (m_registersDock->isHidden() || m_registersLoading.valid())
        return;
    const auto c = registerChip();
    if (!c) {
        m_registersOf.reset();
        m_registers->setNote(tr("Which chip is this? Its registers are described in the same CMSIS pack that programming the flash uses, or in an SVD file."), true);
        return;
    }
    if (m_registersOf == c)
        return;
    m_registersOf = c;
    m_registers->setNote(tr("Reading the description of %1…").arg(c->name), false);
    m_registersLoading = std::async(std::launch::async, [chip = *c] { return std::make_shared<const RegisterMap>(readRegisterMap(registerDescription(chip))); });
    m_registersTimer.start();
}

QStringList MainWindow::keptRegisters(const QString &chip) { return QSettings().value(QStringLiteral("snapshotRegisters/") + chip).toStringList(); }

QStringList MainWindow::riskyRegisters(const QString &chip)
{
    QStringList all = QSettings().value(QStringLiteral("hangingRegisters/") + chip).toStringList();
    // Found by trying: without a clock, these never answer.
    if (chip.startsWith(QLatin1String("MCXN")))
        all << QStringLiteral("RTC0") << QStringLiteral("RTC_SUBSYSTEM0");
    if (chip == QLatin1String("ESP32-C6")) // not these either, though the app recovers from that by itself
        all << QStringLiteral("IEEE802154") << QStringLiteral("MCPWM0");
    return all;
}

void MainWindow::busStuck()
{
    std::vector<uint32_t> suspects;
    QStringList names;
    const int group = m_capturing ? m_capturing->progress.group.load() : -1;
    if (group >= 0)
        names << QString::fromStdString(m_capturing->registers[size_t(group)].name);
    else if (m_registerWritten && m_registerTimer.elapsed() < 5000)
        suspects = {*m_registerWritten};
    if (group < 0 && suspects.empty()) {
        suspects = m_registers->untried();
        if (!m_smallReads.empty())
            if (const auto &read = *m_smallReads.front().first; read.values.size() < read.all.size()) // they are read one by one
                suspects.push_back(read.all[read.values.size()].first);
    }
    for (const uint32_t address : suspects)
        names << m_registers->model()->peripheralsAt(address);
    if (names.isEmpty())
        for (const auto *m : m_memories)
            if (const auto memory = m->view()->untried(); !memory.empty())
                m_stuckAt = tr("memory at 0x%1").arg(memory.front(), 8, 16, QLatin1Char('0'));
    names.removeDuplicates();
    const QString chip = group >= 0 ? m_capturing->chip : m_registersOf ? m_registersOf->name : QString();
    if (names.isEmpty() || chip.isEmpty())
        return;
    m_stuckAt = names.join(tr(" or "));
    const QString key = QStringLiteral("hangingRegisters/") + chip;
    QSettings settings;
    QStringList all = settings.value(key).toStringList() + names;
    all.removeDuplicates();
    settings.setValue(key, all);
    if (m_registersOf && m_registersOf->name == chip)
        m_registers->model()->setRisky(riskyRegisters(chip));
}

void MainWindow::updateRegisters()
{
    constexpr int kEveryMs = 500;
    while (!m_smallReads.empty() && m_smallReads.front().second.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        const auto [read, done] = std::move(m_smallReads.front());
        m_smallReads.pop_front();
        m_read[TrafficPanel::Registers] += 4 * read->values.size();
        for (size_t i = 0; i < read->values.size(); i++)
            m_registers->model()->setValue(read->all[i].first, read->values[i]);
    }
    if (!m_smallReads.empty() || (m_smallTimer.isValid() && m_smallTimer.elapsed() < kEveryMs))
        return;
    m_smallTimer.start();
    if (auto all = m_registers->small(); !all.empty() && reads(TrafficPanel::Registers))
        readRegisters(std::move(all));
}

void MainWindow::readRegisters(std::vector<std::pair<uint32_t, uint32_t>> all)
{
    const auto read = std::make_shared<SmallRead>();
    read->all = std::move(all);
    try {
        m_smallReads.emplace_back(read, m_sampler.post([read](probe::Memory &m, probe::RunControl &) {
            read->values.clear();
            for (const auto &[address, size] : read->all) {
                try {
                    read->values.push_back(m.readUnit(address, size));
                } catch (const probe::BusStuck &) {
                    throw;
                } catch (const std::exception &) { // such as if its clock is off
                    m.clearErrors();
                    read->values.push_back(std::nullopt);
                }
            }
        }));
    } catch (const std::exception &e) {
        statusBar()->showMessage(QString::fromLocal8Bit(e.what()), 8000);
    }
}

void MainWindow::writeRegister(const RegisterEdit &edit)
{
    if (refuseInSnapshot())
        return;
    m_registerWritten = edit.to.address;
    m_registerTimer.start();
    try {
        m_requests.push_back(m_sampler.post([edit](probe::Memory &m, probe::RunControl &) {
            uint32_t value = edit.value;
            try {
                if (edit.field)
                    value = withField(edit.to, *edit.field, edit.to.readable ? m.readUnit(edit.to.address, edit.to.size) : 0, value);
                probe::Bytes bytes;
                for (uint32_t i = 0; i < edit.to.size; i++)
                    bytes.push_back(uint8_t(value >> (8 * i)));
                m.writeBytes(edit.to.address, bytes);
            } catch (const probe::BusStuck &) {
                throw;
            } catch (const std::exception &) {
                m.clearErrors();
                throw std::runtime_error(tr("%1 cannot be written. Its clock may be off").arg(edit.to.name).toLocal8Bit().toStdString());
            }
        }));
    } catch (const std::exception &e) {
        statusBar()->showMessage(QString::fromLocal8Bit(e.what()), 8000);
    }
    m_sampler.watcher().clear(); // that round may have read the old value
    m_valueTimer.invalidate();
    m_smallTimer.invalidate();
}

void MainWindow::setCatchResets(bool on) { m_catchResets->setChecked(on); }

void MainWindow::setStopAtMain(bool on) { m_stopAtMain->setChecked(on); }

void MainWindow::showBuiltIns()
{
    m_debugger->breakpointPanel()->setBuiltIns({
        {tr("Any fault"), tr("before its handler"), m_catchFaults->toolTip(), m_catchFaults->isChecked()},
        {tr("Reset"), tr("not from here"), m_catchResets->toolTip(), m_catchResets->isChecked()},
        {tr("main"), tr("after programming"), tr("Stop at main afterwards, in the menu of Program"), m_stopAtMain->isChecked()},
    });
}

std::optional<Chip> MainWindow::askChip()
{
    const auto old = chip();
    ChipDialog dialog(old ? old->name : QString(), this);
    if (dialog.exec() != QDialog::Accepted || !dialog.chip())
        return std::nullopt;
    setChip(*dialog.chip());
    return dialog.chip();
}

void MainWindow::program()
{
    if (m_programming) {
        m_programming->progress.cancel = true;
        return;
    }
    if (m_capturing || refuseInSnapshot() || !leaveCopy())
        return;
    if (!m_elfOrigin.isEmpty()) {
        statusBar()->showMessage(tr("This program is from a snapshot, and %1 is gone. Open the ELF to program first.").arg(m_elfOrigin), 10000);
        return;
    }
    if (m_elfPath.isEmpty()) {
        statusBar()->showMessage(tr("Open the firmware's ELF first."), 5000);
        return;
    }
    if (otherCore()) {
        m_programError = tr("programs are written through core 0. Disconnect, and choose that one next to the SWD clock");
        statusBar()->showMessage(tr("Cannot program: %1").arg(m_programError), 15000);
        return;
    }
    if (m_gdb && m_gdb->connected()) {
        statusBar()->showMessage(tr("Another GDB is connected through Serve GDB. Disconnect it first."), 8000);
        return;
    }
    // It may have been built again since.
    if (QFileInfo(m_elfPath).lastModified() != m_elfTime && !openElf(m_elfPath))
        return;
    for (const QString &path : programs().mid(1))
        if (const auto it = std::find_if(m_others.begin(), m_others.end(), [&](const auto &o) { return o->path == path; });
            QFileInfo(path).lastModified() != (*it)->time && !addProgram(path) && m_programAll->isChecked())
            return;
    m_programError.clear();
    auto p = std::make_shared<Programming>();
    try {
        p->image = probe::imageToProgram(m_elfPath.toStdString());
        p->all = m_programAll->isChecked() && !m_others.empty();
        if (p->all)
            for (const auto &o : m_others) {
                auto more = probe::imageToProgram(o->path.toStdString());
                for (const auto &a : more.segments)
                    for (const auto &b : p->image.segments)
                        if (a.address < b.address + b.data.size() && b.address < a.address + a.data.size())
                            throw std::runtime_error(tr("%1 is for the same place as another program. Remove one of them first").arg(nameOf(o->path)).toLocal8Bit().toStdString());
                p->image.segments.insert(p->image.segments.end(), std::make_move_iterator(more.segments.begin()), std::make_move_iterator(more.segments.end()));
            }
        const auto inRam = [](const probe::Segment &s) { return probe::usuallyRam(s.address); };
        if (!std::all_of(p->image.segments.begin(), p->image.segments.end(), inRam)) {
            // Another program is probably for the same chip, but that is worth a question.
            const bool known = QSettings().value(QStringLiteral("chips")).toMap().contains(m_elfPath) && chip();
            // A GDB server usually programs flash itself. If not, our routines are for a chip that was chosen.
            const bool server = m_kind->currentData().toInt() == int(probe::Endpoint::Kind::GdbServer);
            const auto c = !p->image.chip.empty() ? ownChip(QString::fromStdString(p->image.chip)) : known ? chip() : server ? std::nullopt : askChip();
            if (!c && !server)
                return;
            try {
                if (c)
                    p->algorithms = flashAlgorithms(*c);
            } catch (const std::exception &) {
                if (!server)
                    throw;
            }
            p->flash = true;
            p->image.entry = firstEntry();
        }
    } catch (const std::exception &e) {
        m_programError = QString::fromLocal8Bit(e.what());
        statusBar()->showMessage(tr("Cannot program: %1").arg(m_programError), 15000);
        return;
    }
    p->after = m_programAfter ? *m_programAfter : m_stopAtMain->isChecked() ? probe::AfterProgram::StopAtMain : probe::AfterProgram::Run;
    if (m_sampler.status().state != State::Running)
        start();
    statusBar()->clearMessage(); // it would hide the progress
    m_programming = std::move(p);
    tick(); // it begins once there is a connection
}

void MainWindow::beginProgramming()
{
    // GDB would not understand what happens to the core.
    m_ownGdb.reset();
    m_debugger->gdb().disconnected();
    if (m_rtos)
        m_rtos->clear();
    m_programmed = m_sampler.post([p = m_programming](probe::Memory &memory, probe::RunControl &core) {
        p->result = probe::programTarget(memory, core, p->algorithms, p->image, p->after, p->progress);
    });
}

void MainWindow::checkProgramming()
{
    if (!m_programming)
        return;
    const auto state = m_sampler.status().state;
    if (!m_programmed.valid()) {
        if (state == State::Running)
            beginProgramming();
        else if (state != State::Connecting) { // the status says why
            m_programError = QString::fromStdString(m_sampler.status().error);
            m_programming.reset();
        }
        return;
    }
    if (m_programmed.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
        return;
    const auto p = std::exchange(m_programming, {});
    try {
        m_programmed.get();
        m_programResult = p->result;
        m_sampler.programLoaded(p->all);
        m_checkPlaces = true;
        QString text = !p->flash ? tr("Loaded %L1 bytes into RAM").arg(p->result.bytes)
                                 : p->result.byServer ? tr("Programmed and checked %L1 bytes. The GDB server writes only what differs").arg(p->result.bytes)
                                 : p->result.written ? tr("Programmed and checked %L1 bytes. %2 of %3 sectors had changed")
                                                           .arg(p->result.bytes).arg(p->result.written).arg(p->result.sectors)
                                                     : tr("The flash already holds this program, so nothing was written");
        if (p->result.mainAfter)
            text += tr(". It did not get to main within %1 seconds, so it was left running").arg(p->result.mainAfter);
        statusBar()->showMessage(text, p->result.mainAfter ? 30000 : 10000);
    } catch (const std::exception &e) {
        m_programError = QString::fromLocal8Bit(e.what());
        statusBar()->showMessage(tr("Programming failed: %1").arg(m_programError), 30000);
    }
    m_programmed = {};
    m_attachTried = false;
}

void MainWindow::showStatus(const probe::LiveSampler::Status &status)
{
    m_log->collect();
    m_programAction->setText(m_programming ? tr("Cancel") : tr("Program"));
    m_programAction->setIcon(m_programming ? QIcon::fromTheme(QStringLiteral("process-stop"), style()->standardIcon(QStyle::SP_BrowserStop))
                                     : QIcon::fromTheme(QStringLiteral("run-build-install"), drawnIcon(Drawn::Program)));
    m_programAction->setToolTip(m_programming ? tr("Stop programming. The flash is not complete then")
                                        : tr("Write the program to the target's flash, or RAM if it is made for that, and start it (Ctrl+P)"));
    const bool active = status.state == State::Running || status.state == State::Connecting;
    m_run->setText(!active ? tr("Connect") : status.recorded ? tr("Close") : tr("Disconnect"));
    m_run->setToolTip(active ? (status.recorded ? tr("Close the snapshot (F5)") : tr("Disconnect from the probe (F5)"))
                             : tr("Connect and sample. Does not reset or halt the target (F5)"));
    m_run->setIcon(active ? QIcon::fromTheme(QStringLiteral("network-disconnect"), style()->standardIcon(QStyle::SP_MediaStop))
                          : QIcon::fromTheme(QStringLiteral("network-connect"), style()->standardIcon(QStyle::SP_MediaPlay)));
    m_expression->setEnabled(!m_elfPath.isEmpty());
    m_clock->setEnabled(!active);
    m_kind->setEnabled(!active);
    m_address->setEnabled(!active);
    m_probe->setEnabled(!active);
    m_core->setEnabled(!active);

    // While GDB is connected it is in charge, and would lose track otherwise. Halting is fine.
    const bool running = status.state == State::Running, gdb = m_gdb && m_gdb->connected();
    const bool halted = running && status.core == probe::RunControl::State::Halted;
    m_halt->setText(halted ? tr("Continue") : tr("Halt"));
    m_halt->setIcon(halted ? QIcon::fromTheme(QStringLiteral("debug-run"), style()->standardIcon(QStyle::SP_MediaSeekForward))
                           : QIcon::fromTheme(QStringLiteral("debug-pause"), style()->standardIcon(QStyle::SP_MediaPause)));
    const auto session = m_debugger->gdb().state();
    const bool connecting = session == GdbSession::State::Connecting, source = session == GdbSession::State::Halted;
    m_saveSnapshot->setEnabled(halted && !status.recorded && !m_programming && !m_capturing);
    m_programAction->setEnabled(!m_elfPath.isEmpty() && !status.recorded && !m_capturing);
    m_halt->setEnabled(running && !status.recorded && !(halted && gdb) && !connecting);
    m_step->setEnabled(halted && !status.recorded && !gdb && !connecting && session != GdbSession::State::Running);
    for (auto *a : {m_stepOver, m_stepInto, m_stepOut})
        a->setEnabled(running && source && !status.recorded);
    m_toggleBreak->setEnabled(session != GdbSession::State::Off);
    m_reset->setEnabled(running && !status.recorded && !gdb && !connecting);
    m_resetHalt->setEnabled(running && !status.recorded && !gdb && !connecting);
    const bool pin = !status.recorded && !gdb && !connecting && status.state != State::Connecting && !m_elfPath.isEmpty() &&
                     m_kind->currentData().toInt() != int(probe::Endpoint::Kind::GdbServer);
    m_pinReset->setEnabled(pin);
    m_resetButton->setEnabled(((running && !status.recorded && !gdb && !connecting) || pin) && !m_programming);
    m_serve->setEnabled(!connecting && !m_debugger->gdb().attached());
    const auto holds = [](const History &h) { return !h.empty() && !h.variables().empty(); };
    const bool hasData = holds(m_history) || holds(m_streamHistory) || std::any_of(m_writes.begin(), m_writes.end(), holds);
    m_exportView->setEnabled(hasData);
    m_exportAll->setEnabled(hasData);
    const bool recorded = m_plot->recorded().has_value();
    m_clearPlot->setEnabled(!m_recording && recorded);
    m_markers->setEnabled(recorded);
    m_pause->setEnabled(recorded || m_plot->paused());

    switch (status.state) {
    case State::Stopped: m_state->setText(tr("Not connected")); break;
    case State::Connecting: m_state->setText(tr("Connecting…")); break;
    case State::Failed:
        if (status.stuck)
            m_state->setText(tr("⚠ The chip's bus is stuck%1. To free it, choose Reset through the pin in the Reset menu").arg(m_stuckAt.isEmpty() ? QString() : tr(", after an access to %1").arg(m_stuckAt)));
        else
            m_state->setText(tr("Disconnected: %1").arg(QString::fromStdString(status.error)));
        break;
    case State::Running:
        m_state->setText(tr("%1  ·  %L2 samples/s%3  ·  %4")
                             .arg(QString::fromStdString(status.connection)).arg(m_rate, 0, 'f', 0)
                             .arg(m_thinner.rate() > 0 && m_thinner.rate() < m_rate ? tr(", %L1 kept").arg(qRound(m_thinner.rate())) : QString())
                             .arg(status.coreHz > 0 ? tr("target clock %1 MHz").arg(status.coreHz / 1e6, 0, 'f', 2)
                                                    : status.chipTimer ? tr("timed by the chip")
                                                    : (status.sleeps ? tr("the cycle counter stops while the core sleeps, times are approximate") : tr("no steady cycle counter, times are approximate"))) +
                         streamText(status));
        if (!halted && !m_others.empty() && !m_running.isEmpty())
            m_state->setText(m_state->text() + QStringLiteral("  ·  ") + tr("in %1").arg(nameOf(m_running)));
        auto resets = m_recording ? m_recording->resets : status.restartTimes;
        if (!m_recording)
            std::erase_if(resets, [this](double t) { return t <= m_clearedAt; });
        m_plot->setResets(std::move(resets));
        if (halted)
            m_state->setText(QStringLiteral("%1  ·  %2").arg(QString::fromStdString(status.connection), haltText(status)));
        else if (status.core == probe::RunControl::State::Held)
            m_state->setText(tr("%1  ·  this core is off or held in reset, until another core starts it").arg(QString::fromStdString(status.connection)));
        else if (!status.liveReads)
            m_state->setText(tr("%1  ·  running").arg(QString::fromStdString(status.connection)));
        if (!halted) {
            m_loggedHalt.clear();
        } else if (status.haltReason != probe::RunControl::Reason::Step && status.haltReason != probe::RunControl::Reason::Request) {
            // While GDB has it running, it stops only for a moment, to check a condition or log a message.
            const bool passing = m_debugger->gdb().state() == GdbSession::State::Running;
            if (const QString text = haltText(status); !passing && text != m_loggedHalt)
                m_log->add(m_loggedHalt = text);
        }
        if (gdb)
            m_state->setText(m_state->text() + QStringLiteral("  ·  ") + tr("GDB connected"));
        break;
    }
    if (m_programming) {
        const auto &p = m_programming->progress;
        static const char *const steps[] = {QT_TR_NOOP("comparing"), QT_TR_NOOP("erasing"), QT_TR_NOOP("writing"), QT_TR_NOOP("checking")};
        const uint32_t total = p.total;
        m_state->setText(tr("Programming: %1, %2%").arg(tr(steps[int(p.step.load())])).arg(total ? int(100.0 * p.done / total) : 0));
        for (auto *a : {m_halt, m_step, m_stepOver, m_stepInto, m_stepOut, m_toggleBreak, m_reset, m_resetHalt, m_serve, m_run})
            a->setEnabled(false);
    } else if (m_capturing) {
        m_state->setText(tr("Saving a snapshot: %L1 KB so far").arg(m_capturing->progress.bytes / 1024));
        for (auto *a : {m_halt, m_step, m_stepOver, m_stepInto, m_stepOut, m_toggleBreak, m_reset, m_resetHalt, m_serve})
            a->setEnabled(false);
        m_run->setEnabled(true); // that cancels it
    } else {
        m_run->setEnabled(!m_elfPath.isEmpty());
    }
    QStringList warnings;
    if (!m_elfPath.isEmpty() && !m_program.typed)
        warnings << tr("⚠ No debug info: types are guessed, so floats show as integers");
    if (status.recorded && !m_snapshotChanged.isEmpty())
        warnings << tr("⚠ %1 was built again since this snapshot, so names and values may be wrong").arg(m_snapshotChanged.join(QStringLiteral(", ")));
    if (!status.liveReads && !status.recorded)
        warnings << tr("⚠ This GDB server cannot read memory while the core runs, so there are no live plots");
    if (const auto wrong = mismatches(status); !wrong.isEmpty() && !m_programming)
        warnings << (m_others.empty() ? tr("⚠ The target is not running this ELF, so values may be wrong")
                                      : tr("⚠ The target does not hold this version of %1").arg(wrong.join(QStringLiteral(", "))));
    if (running && !m_programming && !m_running.isEmpty() && m_running != shownProgram())
        warnings << tr("⚠ The core is in %1, so the values of %2 may be left over or overwritten").arg(nameOf(m_running), nameOf(shownProgram()));
    if (status.streamOverrun)
        warnings << tr("⚠ RTT buffer full: the firmware is probably dropping data");
    if (running && !halted && status.core == probe::RunControl::State::LockedUp)
        warnings << tr("⚠ The core has locked up after a fault: %1").arg(m_fault.isEmpty() ? tr("unknown") : m_fault);
    else if (running && !halted && !m_fault.isEmpty())
        warnings << tr("⚠ The program is in a fault handler: %1").arg(m_fault);
    if (status.dropped)
        warnings << tr("⚠ %L1 samples dropped").arg(status.dropped);
    QStringList now; // without their numbers, or some would come again and again
    for (const QString &w : warnings) {
        static const QRegularExpression digits(QStringLiteral("[0-9][0-9.,]*"));
        now << QString(w).remove(digits);
        if (!m_loggedWarnings.contains(now.last()))
            m_log->add(w, true);
    }
    m_loggedWarnings = now;
    if (status.restarts && !m_programming)
        // Last, as the log has each of them already.
        warnings << (status.restarts == 1 ? tr("⚠ The target was reset at %1 s, but not from here").arg(status.restartTimes.back(), 0, 'f', 1)
                                          : tr("⚠ The target was reset %L1 times, but not from here. Last at %2 s").arg(status.restarts).arg(status.restartTimes.back(), 0, 'f', 1));
    m_warning->setText(warnings.join(QStringLiteral("   ")));
    m_state->setToolTip(m_state->text());
    m_warning->setToolTip(warnings.join(QLatin1Char('\n')));
    showPlotHint(status, recorded);
}

void MainWindow::askSwo()
{
    SwoDialog dialog(m_swo, this);
    if (dialog.exec() == QDialog::Accepted)
        setSwo(dialog.settings());
}

std::vector<const History *> MainWindow::plottedHistories() const
{
    std::vector<const History *> all{&m_history, &m_streamHistory};
    for (const auto &h : m_writes)
        all.push_back(&h);
    return all;
}

QStringList MainWindow::tracedNames() const
{
    QStringList names;
    for (const auto &v : m_traced)
        names << QString::fromStdString(v.name);
    return names;
}

void MainWindow::askTraced(const QString &path, bool on)
{
    if (on && !m_recording && refuseInSnapshot())
        return;
    if (on && !m_recording && !m_swo.on) {
        SwoSettings settings = m_swo;
        settings.on = true;
        SwoDialog dialog(settings, this);
        if (dialog.exec() != QDialog::Accepted)
            return;
        setSwo(dialog.settings());
    }
    if (on)
        m_traffic->setOn(TrafficPanel::Swo, true);
    QString error;
    if (!setTraced(path, on, &error))
        statusBar()->showMessage(tr("Cannot record each write to %1: %2").arg(path, error), 15000);
}

bool MainWindow::setTraced(const QString &path, bool on, QString *error)
{
    const auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        return false;
    };
    const auto known = std::find_if(m_traced.begin(), m_traced.end(), [&](const auto &v) { return v.name == path.toStdString(); });
    if (!on) {
        if (known == m_traced.end())
            return true;
        const auto i = known - m_traced.begin();
        std::rotate(m_writes.begin() + i, m_writes.begin() + i + 1, m_writes.begin() + std::ptrdiff_t(m_traced.size()));
        m_writes[m_traced.size() - 1].setVariables({});
        m_writes[m_traced.size() - 1].clear();
        m_traced.erase(known);
        m_writeSlots.erase(m_writeSlots.begin() + i);
    } else if (known == m_traced.end() && m_recording) {
        const auto &all = m_recording->writes;
        const auto t = std::find_if(all.begin(), all.end(), [&](const auto &w) { return w.variables.front().name == (path + eachWrite()).toStdString(); });
        if (t == all.end())
            return fail(tr("there are none in this snapshot"));
        int slot = m_recording->writeSlots[size_t(t - all.begin())];
        for (const auto *slots_ : {&m_slots, &m_streamSlots, &m_writeSlots})
            if (std::find(slots_->begin(), slots_->end(), slot) != slots_->end())
                slot = freeSlot();
        if (slot < 0 || m_traced.size() == kTraced)
            return fail(tr("at most %1 lines can be plotted").arg(PlotWidget::kColors));
        auto &history = m_writes[m_traced.size()];
        history.setVariables(t->variables);
        history.setSteps(true);
        t->fill(history);
        m_traced.push_back(t->variables.front());
        m_traced.back().name = path.toStdString();
        m_writeSlots.push_back(slot);
    } else if (known == m_traced.end()) {
        auto variable = m_program.find(path.toStdString());
        for (const auto &o : m_others)
            if (!variable)
                variable = o->program.find(path.toStdString());
        if (!variable)
            return fail(tr("there is no such variable"));
        const size_t size = probe::typeSize(variable->type);
        if (size > 4 || variable->bitSize || variable->address % size)
            return fail(tr("only aligned variables of 1, 2 or 4 bytes can be recorded"));
        if (m_traced.size() == kTraced)
            return fail(tr("the chip can do that for %1 at most").arg(kTraced));
        const int slot = freeSlot();
        if (slot < 0)
            return fail(tr("at most %1 lines can be plotted").arg(PlotWidget::kColors));
        probe::Variable lane = *variable;
        lane.name += eachWrite().toStdString();
        m_writes[m_traced.size()].setVariables({lane});
        m_writes[m_traced.size()].setSteps(true);
        m_traced.push_back(*variable);
        m_writeSlots.push_back(slot);
    }
    for (auto *panel : {m_variables, m_watch})
        panel->setTraced(tracedNames());
    updateLanes();
    m_plot->update();
    showStatus(m_sampler.status());
    return true;
}

void MainWindow::clearTraced()
{
    for (const QString &name : tracedNames())
        setTraced(name, false);
}

void MainWindow::addWrites(const std::vector<probe::LiveSampler::SwoData::Write> &writes)
{
    std::array<std::vector<double>, kTraced> rows;
    for (const auto &w : writes)
        for (size_t i = 0; i < m_traced.size(); i++) {
            const auto &v = m_traced[i];
            if (v.address != w.address)
                continue;
            const size_t size = probe::typeSize(v.type);
            if (w.size < size) { // which part is not told
                if (!std::exchange(m_partTold, true))
                    m_log->add(tr("Only a part of %1 was written, which the plot of each write leaves out").arg(QString::fromStdString(v.name)));
                continue;
            }
            probe::Variable whole = v;
            whole.address &= w.size - 1; // in what was written, which can be more
            rows[i].insert(rows[i].end(), {w.time, probe::decodeWord(whole, w.value)});
        }
    for (size_t i = 0; i < m_traced.size(); i++)
        m_writes[i].append(m_writes[i].variables(), rows[i]);
}

void MainWindow::setSwo(const SwoSettings &settings)
{
    m_swo = settings;
    m_swo.save();
    if (m_swo.on)
        m_traffic->setOn(TrafficPanel::Swo, true);
    m_swoSilent.invalidate();
}

QString MainWindow::swoNote(const probe::LiveSampler::Status &status) const
{
    using S = probe::LiveSampler::Status::Swo;
    if (!swoOn() || status.state != State::Running || status.recorded)
        return {};
    if (status.swo == S::Failed)
        return tr("No SWO: %1.").arg(QString::fromStdString(status.swoError));
    if (status.swo == S::Running && m_swoSilent.isValid() && m_swoSilent.elapsed() > 2000)
        return tr("Nothing comes through SWO. Is the pin connected to the probe? The log tells how it was set up.");
    return {};
}

std::vector<probe::SwoConfig::Traced> MainWindow::tracedWith(const std::vector<probe::Variable> &others) const
{
    std::vector<probe::SwoConfig::Traced> all;
    for (const auto *list : {swoOn() ? &m_traced : nullptr, &others})
        for (const auto &v : list ? *list : std::vector<probe::Variable>())
            if (const probe::SwoConfig::Traced t{v.address, uint32_t(probe::typeSize(v.type))}; std::find(all.begin(), all.end(), t) == all.end())
                all.push_back(t);
    return all;
}

void MainWindow::updateSwo(const probe::LiveSampler::Status &status)
{
    std::optional<probe::SwoConfig> wanted;
    const auto &program = runningProgramData();
    const bool sysview = program.rttAddress && program.find("_SYSVIEW_Globals.LastTxTimeStamp");
    if (swoOn() || !m_scriptTraced.empty()) {
        try {
            wanted = m_swo.config();
            wanted->text = swoOn();
            wanted->profile = swoOn() && !m_profileDock->isHidden() && reads(TrafficPanel::Profile);
            wanted->interrupts = swoOn() && !m_eventDock->isHidden() && !sysview && reads(TrafficPanel::Events);
            if (!m_recording)
                wanted->traced = tracedWith(m_scriptTraced);
        } catch (const std::exception &e) { // only from a file that somebody else wrote
            probe::logProblem(QStringLiteral("No SWO: %1").arg(QString::fromUtf8(e.what())).toStdString());
            m_swo.on = false;
        }
    }
    m_sampler.setSwo(wanted);
    m_swoEvents = wanted && wanted->interrupts;
    m_terminal->setSwo(swoOn());

    // With the interrupts or samples on, there is always something. The synchronisation comes anyway.
    if (status.swo != probe::LiveSampler::Status::Swo::Running || status.core != probe::RunControl::State::Running || std::exchange(m_swoSeen, status.swoBytes) != status.swoBytes)
        m_swoSilent.invalidate();
    else if (!m_swoSilent.isValid())
        m_swoSilent.start();

    if (const QString note = m_traced.empty() || m_recording || status.state != State::Running ? QString()
                             : !m_swo.on ? tr("Writes are only recorded with SWO on, in the Target menu.")
                             : !swoOn() ? tr("No writes are recorded while SWO is off in the Bandwidth window.")
                             : !swoNote(status).isEmpty() ? swoNote(status)
                             : !status.swoWritesError.empty() ? tr("Writes are not recorded: %1.").arg(QString::fromStdString(status.swoWritesError)) : QString();
        note != m_writesNote) {
        if (statusBar()->currentMessage() == std::exchange(m_writesNote, note))
            statusBar()->clearMessage(); // it is over
        if (!note.isEmpty())
            statusBar()->showMessage(note, 15000);
    }
    const auto got = m_sampler.pollSwo();
    addWrites(got.writes);
    giveWrites(got.writes);
    for (const auto &t : got.texts)
        m_terminal->appendSwo(t.port, t.bytes, t.time);
    if (m_terminal->channel() >= TerminalPanel::kSwo)
        m_terminal->setNote(swoNote(status));
    if (m_swoProfile && !got.counters.empty() && !m_codeHistory.variables().empty())
        m_codeHistory.append({Profile::counter()}, got.counters);
    if (m_swoEvents)
        m_eventLog.add(got.events);
}
