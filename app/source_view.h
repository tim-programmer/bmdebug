// Read-only view of source files in tabs, with breakpoints in the margin.
#pragma once
#include <QDateTime>
#include <QHash>
#include <QPlainTextEdit>
#include <QSet>
#include <QWidget>

class QComboBox;
class QLabel;
class QPushButton;
class QTabWidget;
class QToolButton;

// One file.
class SourceEdit : public QPlainTextEdit {
    Q_OBJECT
public:
    explicit SourceEdit(const QString &path, QWidget *parent = nullptr);

    enum class Mark { On, Off, Conditional, Log };
    const QString &path() const { return m_path; }
    void setCodeLines(const QSet<int> &lines);
    void setMarks(const QHash<int, Mark> &marks);
    // Line 0 for none. `top` tells the place where the core is from that of a caller.
    void setCurrentLine(int line, bool top);
    void showLine(int line);
    void showName(const QString &name); // selects it in the line that is shown
    // At the text cursor, or what is selected.
    QString cursorExpression() const { return expressionAt(textCursor()); }
    int cursorLine() const { return textCursor().blockNumber() + 1; }
    QRect marginRect(int line) const; // for tests

signals:
    void marginClicked(int line);
    void marginMenu(int line, const QPoint &globalPos);
    void hovered(const QString &expression, const QPoint &globalPos);
    void wordMenu(const QString &expression, int line, const QPoint &globalPos);
    void definitionWanted(const QString &expression, int line); // Ctrl+click

protected:
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    bool viewportEvent(QEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void keyReleaseEvent(QKeyEvent *event) override;

private:
    friend class SourceMargin;
    void paintMargin(QPaintEvent *event);
    int lineAt(int y) const;
    QString expressionAt(const QTextCursor &cursor) const;
    QString expressionAt(const QPoint &pos) const { return expressionAt(cursorForPosition(pos)); }
    void updatePointer(Qt::KeyboardModifiers modifiers);
    void updateMargin();
    void highlight();

    QString m_path;
    QWidget *m_margin;
    QSet<int> m_code;
    QHash<int, Mark> m_marks;
    int m_current = 0;
    bool m_top = true;
    QObject *m_highlighter = nullptr;
};

class SourceView : public QWidget {
    Q_OBJECT
public:
    explicit SourceView(QWidget *parent = nullptr);

    void setSources(const QStringList &paths);
    void setElfTime(const QDateTime &time) { m_elfTime = time; }
    void closeAll();
    // Opens the file, or brings its tab to the front. Returns nullptr if it cannot be read.
    SourceEdit *open(const QString &path, int line = 0);
    SourceEdit *current() const;
    QPushButton *findButton() const { return m_find; } // shown if a file is missing
    SourceEdit *find(const QString &path) const;
    QList<SourceEdit *> all() const;
    void setCurrentPlace(const QString &path, int line, bool top); // an empty path for none
    // Goes somewhere else in such a way that back() returns.
    bool jump(const QString &path, int line, const QString &name = {});
    void back() { travel(m_back, m_forward); }
    void forward() { travel(m_forward, m_back); }

signals:
    void opened(SourceEdit *edit);
    void findRequested(const QString &path); // it could not be opened, and the user knows where it is
    void pathsRequested();

private:
    void updateNote();
    struct Place {
        QString path;
        int line;
    };
    void travel(QList<Place> &from, QList<Place> &to);
    void updateTravel();

    QList<Place> m_back, m_forward;
    QToolButton *m_backButton, *m_forwardButton;

    QComboBox *m_files;
    QTabWidget *m_tabs;
    QLabel *m_note;
    QPushButton *m_find;
    QString m_failed;
    QDateTime m_elfTime;
};
