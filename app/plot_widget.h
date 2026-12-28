// Live plot: one lane per variable, each with its own scale, on a shared time axis.
#pragma once
#include "app/history.h"

#include <QColor>
#include <QWidget>
#include <optional>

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

    QSize sizeHint() const override { return {900, 600}; }
    QSize minimumSizeHint() const override { return {300, 160}; }

signals:
    void spanChanged(double seconds);
    void pausedChanged(bool paused);
    void removeRequested(size_t lane);
    void viewMoved(); // by the user, not by new samples

protected:
    void paintEvent(QPaintEvent *) override;
    void wheelEvent(QWheelEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void mouseMoveEvent(QMouseEvent *) override;
    void mouseReleaseEvent(QMouseEvent *) override;
    void leaveEvent(QEvent *) override;
    void contextMenuEvent(QContextMenuEvent *) override;

private:
    void moveView(double end);
    QRectF plotArea() const;

    // Times of the oldest and newest samples of anything plotted.
    std::optional<std::pair<double, double>> recorded() const;

    const std::vector<const History *> m_histories;
    std::vector<int> m_colors;
    double m_span = 1.0;
    std::optional<double> m_viewEnd; // set while paused
    std::optional<double> m_cursorX, m_dragX;
};
