// The functions that take the time, and the lines in them.
#pragma once
#include "app/profile.h"

#include <QHash>
#include <QWidget>

class QComboBox;
class QLabel;
class QTreeWidget;
class QTreeWidgetItem;

class ProfilePanel : public QWidget {
    Q_OBJECT
public:
    explicit ProfilePanel(QWidget *parent = nullptr);

    bool onlyPlot() const; // what is in the plot, rather than everything
    void setOnlyPlot(bool on);
    void show(const Profile::Result &result);
    void clear();
    double share(const QString &function) const; // 0 to 1, or -1 if it is not there
    QTreeWidget *tree() const { return m_tree; }
    QLabel *note() const { return m_note; }

signals:
    void startOver();
    void rangeChanged();
    void placeRequested(const QString &file, int line);
    void codeRequested(uint32_t address);

private:
    void open(const QTreeWidgetItem *item, bool code);

    QComboBox *m_range;
    QLabel *m_note;
    QTreeWidget *m_tree;
    QHash<QString, QTreeWidgetItem *> m_items; // functions
};
