// What the data that is read from the target is for, how much that is, and switches for it.
#pragma once
#include <QWidget>
#include <array>
#include <cstdint>

class QLabel;
class QTreeWidget;
class QTreeWidgetItem;

class TrafficPanel : public QWidget {
    Q_OBJECT
public:
    // The first three are read with each sample, and so slow down each other the most.
    enum Use { Plot, Timeline, Profile, Stream, Events, Values, Tasks, Registers, Memory, Terminal, Swo, Script, Other, Uses };

    explicit TrafficPanel(QWidget *parent = nullptr);

    bool on(Use use) const { return m_on[use]; }
    void setOn(Use use, bool on);
    static bool canSwitch(Use use) { return use < Script; }

    // Bytes per second, and which are wanted at all. The latter are those in panels that are open.
    void show(const std::array<double, Uses> &rates, const std::array<bool, Uses> &wanted, double samples);
    void clear(); // not connected

    double rate(Use use) const { return m_rates[use]; } // as shown
    QTreeWidgetItem *row(Use use) const { return m_rows[use]; }
    QTreeWidget *tree() const { return m_tree; }
    QLabel *note() const { return m_note; }

signals:
    void switched();

private:
    QTreeWidget *m_tree;
    QLabel *m_note;
    std::array<QTreeWidgetItem *, Uses> m_rows{};
    std::array<bool, Uses> m_on;
    std::array<double, Uses> m_rates{}, m_last{}; // the latter: before it was switched off
};
