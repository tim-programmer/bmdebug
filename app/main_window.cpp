#include "app/main_window.h"
#include "app/csv.h"
#include "app/plot_widget.h"
#include "app/spectrum_widget.h"
#include "app/variable_model.h"

#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QDockWidget>
#include <QEvent>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QSaveFile>
#include <QSettings>
#include <QStatusBar>
#include <QStyle>
#include <QToolBar>
#include <QToolButton>
#include <QTreeView>
#include <QVBoxLayout>
#include <algorithm>

using State = probe::LiveSampler::State;

static QString spanText(double s)
{
    return s < 1 ? QStringLiteral("%1 ms").arg(s * 1000, 0, 'g', 3) : QStringLiteral("%1 s").arg(s, 0, 'g', 3);
}

MainWindow::MainWindow()
{
    setWindowTitle(QStringLiteral("bmdebug"));

    // Variables dock.
    m_model = new VariableModel(this);
    m_filter = new VariableFilter(this);
    m_filter->setFilterRole(VariableModel::PathRole);
    m_filter->setRecursiveFilteringEnabled(true);
    m_filter->setSourceModel(m_model);
    m_filter->setFilterCaseSensitivity(Qt::CaseInsensitive);
    auto *search = new QLineEdit;
    search->setPlaceholderText(tr("Filter, e.g. gains.kp"));
    search->setClearButtonEnabled(true);
    m_tree = new QTreeView;
    m_tree->setModel(m_filter);
    m_tree->setUniformRowHeights(true);
    m_tree->setSortingEnabled(true);
    m_tree->sortByColumn(0, Qt::AscendingOrder);
    m_tree->setEditTriggers(QAbstractItemView::NoEditTriggers);
    auto *panel = new QWidget;
    auto *layout = new QVBoxLayout(panel);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addWidget(search);
    layout->addWidget(m_tree);
    auto *dock = new QDockWidget(tr("Variables"));
    dock->setObjectName(QStringLiteral("variables"));
    dock->setWidget(panel);
    addDockWidget(Qt::LeftDockWidgetArea, dock);
    resizeDocks({dock}, {300}, Qt::Horizontal);
    connect(search, &QLineEdit::textChanged, this, &MainWindow::filterChanged);
    connect(m_model, &VariableModel::toggled, this, &MainWindow::select);

    m_plot = new PlotWidget(m_history);
    setCentralWidget(m_plot);
    connect(m_plot, &PlotWidget::removeRequested, this, [this](size_t i) {
        const probe::Variable v = m_selected[i]; // select() changes the list
        select(v, false);
    });

    m_spectrum = new SpectrumWidget(m_history);
    auto *spectrumDock = new QDockWidget(tr("Spectrum"));
    spectrumDock->setObjectName(QStringLiteral("spectrum"));
    spectrumDock->setWidget(m_spectrum);
    addDockWidget(Qt::BottomDockWidgetArea, spectrumDock);
    setCorner(Qt::BottomLeftCorner, Qt::LeftDockWidgetArea);
    spectrumDock->hide();
    connect(m_plot, &PlotWidget::viewMoved, this, [this] { m_spectrum->refresh(m_plot->viewEnd(), true); });

    // Toolbar.
    auto *bar = addToolBar(tr("Main"));
    bar->setObjectName(QStringLiteral("main"));
    bar->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    auto *open = bar->addAction(QIcon::fromTheme(QStringLiteral("document-open"),
                                                 style()->standardIcon(QStyle::SP_DialogOpenButton)), tr("Open ELF…"));
    open->setShortcut(QKeySequence::Open);
    connect(open, &QAction::triggered, this, [this] {
        const QString path = QFileDialog::getOpenFileName(this, tr("Open firmware ELF"),
                                                          QFileInfo(m_elfPath).path(),
                                                          tr("Firmware (*.elf *.axf *.out);;All files (*)"));
        if (!path.isEmpty())
            openElf(path);
    });
    auto *exportButton = new QToolButton;
    exportButton->setText(tr("Export CSV"));
    exportButton->setIcon(QIcon::fromTheme(QStringLiteral("document-export"), style()->standardIcon(QStyle::SP_DialogSaveButton)));
    exportButton->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    exportButton->setPopupMode(QToolButton::InstantPopup);
    auto *exportMenu = new QMenu(exportButton);
    m_exportView = exportMenu->addAction(tr("Visible part of the plot…"), this, [this] { askExport(true); });
    m_exportView->setShortcut(QKeySequence::Save);
    m_exportAll = exportMenu->addAction(tr("Everything recorded…"), this, [this] { askExport(false); });
    m_exportAll->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_S));
    addActions({m_exportView, m_exportAll}); // so the shortcuts work with the menu closed
    exportButton->setMenu(exportMenu);
    bar->addWidget(exportButton);
    bar->addSeparator();
    m_run = bar->addAction(QString());
    m_run->setShortcut(Qt::Key_F5);
    connect(m_run, &QAction::triggered, this, [this] {
        const State s = m_sampler.status().state;
        s == State::Running || s == State::Connecting ? stop() : start();
    });
    m_pause = bar->addAction(QIcon::fromTheme(QStringLiteral("media-playback-pause"),
                                              style()->standardIcon(QStyle::SP_MediaPause)), tr("Freeze view"));
    m_pause->setCheckable(true);
    m_pause->setShortcut(Qt::Key_F6);
    m_pause->setToolTip(tr("Hold the plot still while sampling goes on (F6)"));
    connect(m_pause, &QAction::toggled, m_plot, &PlotWidget::setPaused);
    connect(m_plot, &PlotWidget::pausedChanged, m_pause, &QAction::setChecked);
    auto *spectrum = spectrumDock->toggleViewAction();
    spectrum->setIcon(QIcon::fromTheme(QStringLiteral("view-object-histogram-linear"), QIcon::fromTheme(QStringLiteral("office-chart-line"))));
    spectrum->setShortcut(Qt::Key_F7);
    spectrum->setToolTip(tr("Show the frequency spectrum of a plotted variable (F7)"));
    bar->addAction(spectrum);
    bar->addSeparator();

    bar->addWidget(new QLabel(tr(" Show ")));
    m_span = new QComboBox;
    for (double s : {0.01, 0.05, 0.1, 0.5, 1.0, 5.0, 10.0, 30.0})
        m_span->addItem(spanText(s), s);
    m_span->setCurrentIndex(m_span->findData(m_plot->span()));
    m_span->setPlaceholderText(QStringLiteral("0.0000 ms")); // room for zoomed values
    bar->addWidget(m_span);
    connect(m_span, &QComboBox::activated, this, [this] { m_plot->setSpan(m_span->currentData().toDouble()); });
    connect(m_plot, &PlotWidget::spanChanged, this, [this](double s) {
        m_span->setPlaceholderText(spanText(s));
        m_span->setCurrentIndex(m_span->findData(s)); // -1 shows the placeholder
    });

    bar->addWidget(new QLabel(tr("  SWD clock ")));
    m_clock = new QComboBox;
    for (int mhz : {1, 2, 4, 8, 12, 20})
        m_clock->addItem(tr("%1 MHz").arg(mhz), mhz * 1'000'000);
    m_clock->setToolTip(tr("Takes effect at the next start. Lower it if a cabled probe gives errors."));
    bar->addWidget(m_clock);

    m_state = new QLabel;
    m_warning = new QLabel;
    statusBar()->addWidget(m_state, 1);
    statusBar()->addPermanentWidget(m_warning);

    QSettings settings;
    m_clock->setCurrentIndex(std::max(0, m_clock->findData(settings.value(QStringLiteral("swdHz"), 8'000'000))));
    m_spectrum->setPoints(settings.value(QStringLiteral("spectrumPoints"), 8192).toInt());
    m_spectrum->setDecibels(settings.value(QStringLiteral("spectrumDecibels"), true).toBool());
    resize(1200, 720);
    restoreGeometry(settings.value(QStringLiteral("geometry")).toByteArray());
    restoreState(settings.value(QStringLiteral("windowState")).toByteArray());

    m_timer.setInterval(33);
    connect(&m_timer, &QTimer::timeout, this, &MainWindow::tick);
    showStatus(m_sampler.status());
}

MainWindow::~MainWindow()
{
    QSettings settings;
    settings.setValue(QStringLiteral("geometry"), saveGeometry());
    settings.setValue(QStringLiteral("windowState"), saveState());
    settings.setValue(QStringLiteral("swdHz"), m_clock->currentData());
    settings.setValue(QStringLiteral("spectrumPoints"), m_spectrum->points());
    settings.setValue(QStringLiteral("spectrumDecibels"), m_spectrum->decibels());
    if (!m_elfPath.isEmpty()) {
        QStringList names;
        for (const auto &v : m_selected)
            names << QString::fromStdString(v.name);
        settings.setValue(QStringLiteral("elf"), m_elfPath);
        settings.setValue(QStringLiteral("plotted"), names);
    }
}

bool MainWindow::openElf(const QString &path, bool quiet)
{
    probe::Program program;
    try {
        program = probe::readProgram(path.toStdString());
    } catch (const std::exception &e) {
        if (!quiet)
            QMessageBox::warning(this, tr("Cannot open ELF"), QString::fromLocal8Bit(e.what()));
        return false;
    }
    stop();

    QStringList plotted; // carry the selection over to a rebuilt ELF
    for (const auto &v : m_selected)
        plotted << QString::fromStdString(v.name);
    m_program = std::move(program);
    m_elfPath = QFileInfo(path).absoluteFilePath();
    m_selected.clear();
    m_slots.clear();

    m_model->setProgram(&m_program);
    m_tree->resizeColumnToContents(0);
    m_tree->setColumnWidth(0, std::clamp(m_tree->columnWidth(0), 160, 320));
    applySelection();
    for (const auto &name : plotted)
        setPlotted(name, true);

    setWindowTitle(QStringLiteral("%1 – bmdebug").arg(QFileInfo(path).fileName()));
    showStatus(m_sampler.status());
    return true;
}

bool MainWindow::setPlotted(const QString &name, bool on)
{
    const auto variable = m_program.find(name.toStdString());
    return variable && select(*variable, on);
}

bool MainWindow::select(const probe::Variable &variable, bool on)
{
    const auto it = std::find(m_selected.begin(), m_selected.end(), variable);
    if (on == (it != m_selected.end()))
        return true;
    if (!on) {
        m_slots.erase(m_slots.begin() + (it - m_selected.begin()));
        m_selected.erase(it);
    } else if (m_selected.size() >= PlotWidget::kColors) {
        statusBar()->showMessage(tr("At most %1 variables can be plotted at once.").arg(PlotWidget::kColors), 5000);
        return false;
    } else {
        // Lowest free colour, so the others keep theirs.
        int slot = 0;
        while (std::find(m_slots.begin(), m_slots.end(), slot) != m_slots.end())
            slot++;
        m_selected.push_back(variable);
        m_slots.push_back(slot);
    }
    applySelection();
    return true;
}

void MainWindow::applySelection()
{
    m_history.setVariables(m_selected);
    m_plot->setColors(m_slots);
    m_spectrum->setColors(m_slots);
    m_sampler.setVariables(m_selected);
    showStatus(m_sampler.status());
    showMarks();
}

void MainWindow::showMarks()
{
    std::vector<QColor> colors;
    for (int slot : m_slots)
        colors.push_back(PlotWidget::color(slot, palette()));
    m_model->setMarked(m_selected, colors);
}

void MainWindow::filterChanged(const QString &text)
{
    m_filter->setFilterFixedString(text);
    if (text.size() < 2)
        return;
    // Open the structs that are only shown because of something inside them.
    for (const auto &index : m_model->ancestorsOfMatches(text))
        m_tree->expand(m_filter->mapFromSource(index));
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
    const double from = visibleOnly ? end - m_plot->span() : m_history.time(m_history.begin());
    const double to = visibleOnly ? end : m_history.time(m_history.end() - 1);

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
    if (!exportCsv(path, from, to, &error))
        QMessageBox::warning(this, tr("Cannot export"), tr("Could not write %1: %2").arg(path, error));
}

bool MainWindow::exportCsv(const QString &path, double from, double to, QString *error)
{
    QApplication::setOverrideCursor(Qt::WaitCursor);
    const uint64_t begin = m_history.find(from);
    uint64_t end = m_history.find(to);
    if (end < m_history.end() && m_history.time(end) <= to)
        end++;
    QSaveFile file(path); // replaces an existing file only once everything is written
    const bool ok = file.open(QIODevice::WriteOnly) && writeCsv(m_history, begin, end, file) && file.commit();
    QApplication::restoreOverrideCursor();
    if (ok)
        statusBar()->showMessage(tr("Saved %L1 samples to %2").arg(end - begin).arg(QDir::toNativeSeparators(path)), 5000);
    else if (error)
        *error = file.errorString();
    return ok;
}

void MainWindow::start()
{
    if (m_elfPath.isEmpty()) {
        statusBar()->showMessage(tr("Open the firmware's ELF first."), 5000);
        return;
    }
    probe::LiveSampler::Config config;
    config.swdHz = m_clock->currentData().toUInt();
    config.codeAddress = m_program.codeAddress;
    config.code = m_program.code;
    m_history.clear();
    m_plot->setPaused(false);
    m_rate = 0;
    m_rateFrom = 0;
    m_sampler.start(std::move(config));
    m_timer.start();
    tick();
}

void MainWindow::stop()
{
    m_sampler.stop();
    tick(); // collect the last samples
}

void MainWindow::tick()
{
    const auto status = m_sampler.status(); // before poll(), so nothing sent by then is missed
    for (const auto &batch : m_sampler.poll())
        m_history.append(*batch.variables, batch.rows);
    if (m_history.empty()) {
        m_rateTimer.start(); // do not count the time it takes to connect
    } else if (m_rateTimer.elapsed() >= 500) {
        m_rate = double(m_history.end() - m_rateFrom) * 1000 / double(m_rateTimer.restart());
        m_rateFrom = m_history.end();
    }
    if (status.state == State::Stopped || status.state == State::Failed)
        m_timer.stop();
    if (!m_plot->paused())
        m_plot->update();
    m_spectrum->refresh(m_plot->viewEnd(), !m_timer.isActive());
    showStatus(status);
}

void MainWindow::showStatus(const probe::LiveSampler::Status &status)
{
    const bool active = status.state == State::Running || status.state == State::Connecting;
    m_run->setText(active ? tr("Stop") : tr("Start"));
    m_run->setToolTip(active ? tr("Disconnect from the probe (F5)")
                             : tr("Connect and sample. Does not reset or halt the target (F5)"));
    m_run->setIcon(active ? QIcon::fromTheme(QStringLiteral("media-playback-stop"), style()->standardIcon(QStyle::SP_MediaStop))
                          : QIcon::fromTheme(QStringLiteral("media-playback-start"), style()->standardIcon(QStyle::SP_MediaPlay)));
    m_clock->setEnabled(!active);
    const bool hasData = !m_history.empty() && !m_history.variables().empty();
    m_exportView->setEnabled(hasData);
    m_exportAll->setEnabled(hasData);

    switch (status.state) {
    case State::Stopped: m_state->setText(tr("Not connected")); break;
    case State::Connecting: m_state->setText(tr("Connecting…")); break;
    case State::Failed: m_state->setText(tr("Stopped: %1").arg(QString::fromStdString(status.error))); break;
    case State::Running:
        m_state->setText(tr("%1  ·  %L2 samples/s  ·  %3")
                             .arg(QString::fromStdString(status.probeName)).arg(m_rate, 0, 'f', 0)
                             .arg(status.coreHz > 0 ? tr("target clock %1 MHz").arg(status.coreHz / 1e6, 0, 'f', 2)
                                                    : tr("no steady cycle counter, times are approximate")));
        break;
    }
    QStringList warnings;
    if (!m_elfPath.isEmpty() && !m_program.typed)
        warnings << tr("⚠ No debug info: types are guessed, so floats show as integers");
    if (status.programMismatch)
        warnings << tr("⚠ The target is not running this ELF, so values may be wrong");
    if (status.dropped)
        warnings << tr("⚠ %L1 samples dropped").arg(status.dropped);
    m_warning->setText(warnings.join(QStringLiteral("   ")));
}
