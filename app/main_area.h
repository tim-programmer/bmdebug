// The middle of the window: the plot, and next to it or in another tab the source.
#pragma once
#include <QByteArray>
#include <QList>
#include <QWidget>

class QSplitter;
class QTabBar;
class QToolButton;

class MainArea : public QWidget {
    Q_OBJECT
public:
    MainArea(QWidget *plot, QWidget *source, QWidget *parent = nullptr);

    void setSourceOn(bool on); // without it there is only the plot, and no tabs
    bool sourceOn() const { return m_sourceOn; }
    void setSideBySide(bool on);
    bool sideBySide() const { return m_sideBySide; }
    // Brings it to the front, if they are not side by side.
    void showSource(bool source);
    bool isSourceShown() const; // rather than being behind the plot
    QTabBar *tabs() const { return m_tabs; }
    QToolButton *sideButton() const { return m_side; }

    QByteArray save() const;
    void restore(const QByteArray &saved); // nothing or nonsense: as at first

private:
    void update();
    QList<int> sizes() const;

    QWidget *m_plot, *m_source;
    QTabBar *m_tabs;
    QToolButton *m_side;
    QWidget *m_head;
    QSplitter *m_splitter;
    bool m_sourceOn = false, m_sideBySide = false;
    QList<int> m_sizes{1000, 1000}; // of both, while they are next to each other
};
