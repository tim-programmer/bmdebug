// What is known about a fault, at a glance and to copy. It does not block the window.
#pragma once
#include <QDialog>
#include <vector>

class QCheckBox;
class QLabel;
class QPushButton;
class QTreeWidget;

class FaultDialog : public QDialog {
    Q_OBJECT
public:
    explicit FaultDialog(QWidget *parent);

    struct Row {
        QString name, value, meaning;
        bool part = false; // of the one before, such as a bit that is set
        bool operator==(const Row &) const = default;
    };
    struct Content {
        QString what, where, hint, note;
        std::vector<Row> faults, saved, stack;
        bool canShow = false, canHalt = false;
    };
    void show(const Content &content);
    void setOld(); // the program has gone on since
    QString text() const; // everything, for a bug report
    const Content &content() const { return m_content; }
    QCheckBox *always() const { return m_always; }

signals:
    void showCode();
    void halt();
    void saveSnapshot();

private:
    Content m_content;
    QLabel *m_what, *m_where, *m_hint, *m_note;
    QTreeWidget *m_faults, *m_saved, *m_stack;
    QPushButton *m_code, *m_halt, *m_snapshot;
    QCheckBox *m_always;
};
