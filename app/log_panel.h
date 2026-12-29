// What happened, with times, to look back at and to copy.
#pragma once
#include <QDateTime>
#include <QWidget>

class QPlainTextEdit;

class LogPanel : public QWidget {
    Q_OBJECT
public:
    explicit LogPanel(QWidget *parent = nullptr);

    void add(const QString &text, bool problem = false, const QDateTime &time = QDateTime::currentDateTime());
    void collect(); // what the probe library has to say
    QString report() const; // all of it, and what it ran on
    static QString version(); // of bmdebug: the commit
    QPlainTextEdit *output() const { return m_output; }

private:
    void save();

    QPlainTextEdit *m_output;
};
