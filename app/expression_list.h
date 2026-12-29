// The expressions of a program, to switch their lines in the plot on and off.
#pragma once
#include <QColor>
#include <QStringList>
#include <QTreeWidget>
#include <map>

// Hidden while there are none.
class ExpressionList : public QTreeWidget {
    Q_OBJECT
public:
    explicit ExpressionList(QWidget *parent = nullptr);

    // `plotted` are those that are on, with their colours.
    void show(const QStringList &all, const std::map<QString, QColor> &plotted);

    QSize sizeHint() const override;

signals:
    void toggled(const QString &text, bool on);
    void changeRequested(const QString &text);
    void removeRequested(const QString &text);

protected:
    void keyPressEvent(QKeyEvent *event) override;
};
