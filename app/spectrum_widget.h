// Live spectrum of one plotted variable.
#pragma once
#include "app/spectrum.h"

#include <QElapsedTimer>
#include <QWidget>

class QComboBox;
class QLabel;

class SpectrumWidget : public QWidget {
    Q_OBJECT
public:
    explicit SpectrumWidget(std::vector<const History *> histories, QWidget *parent = nullptr);

    // Call after the lanes change.
    void setColors(const std::vector<int> &slots_);
    // Analyses the samples up to time `end`. Does nothing while hidden, or, unless
    // `force` is set, within 100 ms of the last time.
    void refresh(double end, bool force = false);

    const std::optional<Spectrum> &spectrum() const { return m_spectrum; }
    bool select(const QString &variable);
    int points() const;
    void setPoints(int points);
    bool decibels() const;
    void setDecibels(bool on);

protected:
    void showEvent(QShowEvent *) override;

private:
    class View;
    const std::vector<const History *> m_histories;
    std::vector<int> m_slots;
    std::optional<Spectrum> m_spectrum;
    double m_end = 0;
    QElapsedTimer m_last;
    QComboBox *m_variable, *m_points, *m_scale;
    QLabel *m_info;
    View *m_view;
};
