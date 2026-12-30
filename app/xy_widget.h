// One plotted variable against another, such as the two currents of a motor.
#pragma once
#include "app/history.h"

#include <QElapsedTimer>
#include <QPointF>
#include <QRectF>
#include <QWidget>
#include <optional>

class QCheckBox;
class QComboBox;
class QLabel;

class XyWidget : public QWidget {
    Q_OBJECT
public:
    explicit XyWidget(std::vector<const History *> histories, QWidget *parent = nullptr);

    // Call after the lanes change.
    void setColors(const std::vector<int> &slots_);
    // Shows the samples in that time. Does nothing while hidden, or, unless `force` is set,
    // within 50 ms of the last time.
    void refresh(double from, double to, bool force = false);

    QString x() const, y() const;
    // False if they are not plotted, or sampled at different times.
    bool select(const QString &x, const QString &y);
    bool lines() const, sameScale() const;
    void setLines(bool on);
    void setSameScale(bool on);

    size_t samples() const { return m_samples; } // in that time. Of very many, only some are drawn
    const std::vector<QPointF> &points() const { return m_points; }
    std::optional<QRectF> bounds() const;        // of their values

protected:
    void showEvent(QShowEvent *) override;

private:
    class View;
    void listY();
    void again() { refresh(m_from, m_to, true); }
    std::optional<std::pair<Lane, Lane>> chosen() const;

    const std::vector<const History *> m_histories;
    std::vector<int> m_slots;
    double m_from = 0, m_to = 0;
    std::vector<QPointF> m_points; // NaN where there is a gap
    size_t m_samples = 0;
    QElapsedTimer m_last;
    QComboBox *m_x, *m_y;
    QCheckBox *m_lines, *m_same;
    QLabel *m_info;
    View *m_view;
};
