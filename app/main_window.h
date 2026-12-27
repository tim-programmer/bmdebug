#pragma once
#include "app/history.h"
#include "probe/live_sampler.h"

#include <QElapsedTimer>
#include <QMainWindow>
#include <QTimer>

class PlotWidget;
class SpectrumWidget;
class QAction;
class QComboBox;
class QLabel;
class QTreeView;
class VariableFilter;
class VariableModel;

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    MainWindow();
    ~MainWindow() override;

    bool openElf(const QString &path, bool quiet = false);
    // Ticks a variable by its path, such as "motor.gains.kp". Returns false if it
    // cannot be plotted.
    bool setPlotted(const QString &name, bool on);
    void start();
    void stop();

    // Saves the samples from time `from` to `to`. On failure, `error` says why.
    bool exportCsv(const QString &path, double from, double to, QString *error = nullptr);

    const History &history() const { return m_history; }
    PlotWidget *plot() const { return m_plot; }
    SpectrumWidget *spectrum() const { return m_spectrum; }
    double sampleRate() const { return m_rate; }

protected:
    void changeEvent(QEvent *event) override;

private:
    void tick();
    bool select(const probe::Variable &variable, bool on);
    void applySelection();
    void showMarks();
    void askExport(bool visibleOnly);
    void filterChanged(const QString &text);
    void showStatus(const probe::LiveSampler::Status &status);

    History m_history;
    probe::LiveSampler m_sampler;
    probe::Program m_program;
    QString m_elfPath;
    std::vector<probe::Variable> m_selected;
    std::vector<int> m_slots; // colour of each selected variable

    VariableModel *m_model;
    VariableFilter *m_filter;
    QTreeView *m_tree;
    PlotWidget *m_plot;
    SpectrumWidget *m_spectrum;
    QAction *m_run, *m_pause, *m_exportView, *m_exportAll;
    QComboBox *m_clock, *m_span;
    QLabel *m_state, *m_warning;
    QTimer m_timer;
    QElapsedTimer m_rateTimer;
    uint64_t m_rateFrom = 0;
    double m_rate = 0;
};
