// Live plot: one lane per variable, each with its own scale, on a shared time axis.
#pragma once
#include "app/event_log.h"
#include "app/history.h"
#include "app/measure.h"

#include <QColor>
#include <QWidget>
#include <optional>

class QScrollBar;

QString durationText(double seconds); // such as "12.5 µs"

class PlotWidget : public QWidget {
    Q_OBJECT
public:
    static constexpr int kColors = 8;
    // Colour `slot` for a light or dark background, taken from `palette`.
    static QColor color(int slot, const QPalette &palette);

    explicit PlotWidget(std::vector<const History *> histories, QWidget *parent = nullptr);

    // Colour slot for each lane, in the order of lanesOf().
    void setColors(std::vector<int> slots_);
    double span() const { return m_span; }
    void setSpan(double seconds);
    bool paused() const { return m_viewEnd.has_value(); }
    void setPaused(bool paused);
    double viewEnd() const; // time at the right-hand edge
    std::optional<std::pair<double, double>> recorded() const; // first and last time that there is anything of

    // Below the lanes: which task was running, one row each. `history` holds the id of the one
    // that ran as its only variable, and may be null or have none. Ids without a row share one.
    struct TaskRow {
        uint32_t id;
        QString name;
        bool idle;
        bool operator==(const TaskRow &) const = default;
    };
    void setTaskHistory(const History *history) { m_taskHistory = history; }
    void setTasks(std::vector<TaskRow> rows);
    const std::vector<TaskRow> &tasks() const { return m_tasks; }
    // What the firmware has recorded itself. While set, it takes the place of the above.
    void setEvents(const EventLog *log);
    void showTime(double t); // pauses, with that in the middle

    // Two times, in any order, to tell the difference between. They can be dragged, and then
    // snap to events that are close by, unless Shift is held.
    void setMarkers(std::optional<std::pair<double, double>> times);
    std::optional<std::pair<double, double>> markers() const { return m_markers; }
    void placeMarkers(); // pauses, with both in view
    // Of the part between the markers, or without them of all that is in view.
    void setStatistics(bool on);
    bool statisticsShown() const { return m_statistics; }
    QString laneNote(size_t lane, bool split = false) const; // what these two show about it, if anything
    QString markerNote(bool brief = false) const;

    // Shown as a line in the lane of its variable. `at` is where it struck last.
    void setTrigger(std::optional<Trigger::Setup> trigger, std::optional<double> at = {});

    // Times at which the target was reset, in order.
    void setResets(std::vector<double> times);
    const std::vector<double> &resets() const { return m_resets; }

    QSize sizeHint() const override { return {900, 600}; }
    QSize minimumSizeHint() const override { return {300, 160}; }

signals:
    void spanChanged(double seconds);
    void pausedChanged(bool paused);
    void removeRequested(size_t lane);
    void changeRequested(size_t lane); // for an expression
    // The context menu also has the widget's own actions().
    void triggerRequested(size_t lane);
    void markersChanged(bool any);
    void viewMoved(); // by the user, not by new samples

protected:
    bool event(QEvent *) override;
    void paintEvent(QPaintEvent *) override;
    void keyPressEvent(QKeyEvent *) override;
    void wheelEvent(QWheelEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void leaveEvent(QEvent *) override;
    void contextMenuEvent(QContextMenuEvent *) override;

private:
    void zoom(double steps, double anchor);
    void moveView(double end);
    double timeAt(double x) const;
    double eventNear(double t) const; // the time of the nearest event that is drawn close by, or else `t`
    int noteRows(double available) const;
    int markerNear(double x) const; // 0, 1, or -1
    void drawMarkers(QPainter &p, const QRectF &area) const;
    QRectF plotArea() const;
    QRectF laneArea() const; // without the timeline
    int laneAt(double y) const;
    bool hasTimeline() const { return m_events || (m_taskHistory && !m_taskHistory->variables().empty()); }
    size_t timelineRows() const { return m_events ? m_events->rows().size() : m_tasks.size() + 1; }
    void drawResets(QPainter &p, const QRectF &area) const;
    void drawEvents(QPainter &p, const QRectF &area, const std::vector<double> &timeTicks) const;
    void drawTimeline(QPainter &p, const QRectF &area, const std::vector<double> &timeTicks) const;

    QScrollBar *m_lanes; // scrolls whole lanes, leaving the timeline and time axis in place
    int m_wheel = 0; // partial wheel steps from a touchpad
    const std::vector<const History *> m_histories;
    const History *m_taskHistory = nullptr;
    const EventLog *m_events = nullptr;
    std::vector<TaskRow> m_tasks;
    std::vector<int> m_colors;
    std::vector<double> m_resets;
    double m_span = 1.0;
    std::optional<double> m_viewEnd; // set while paused
    std::optional<double> m_cursorX, m_dragX;
    std::optional<std::pair<double, double>> m_markers;
    int m_dragMarker = -1;
    bool m_statistics = false;
    std::optional<Trigger::Setup> m_trigger;
    std::optional<double> m_triggeredAt;
};
