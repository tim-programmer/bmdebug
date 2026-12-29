// Lists of the functions and of the source files of a program, to go to them.
#pragma once
#include "probe/code_index.h"

#include <QSet>
#include <QTimer>
#include <QWidget>
#include <future>

class QLabel;
class QLineEdit;
class QSortFilterProxyModel;
class QStandardItem;
class QStandardItemModel;
class QTreeView;

// A list with a filter. A click or Enter picks a row.
class CodeList : public QWidget {
    Q_OBJECT
public:
    CodeList(const QStringList &headers, const QString &filterHint, QWidget *parent = nullptr);

    void setRows(const QList<QList<QStandardItem *>> &rows);
    void setNote(const QString &text); // empty for none
    QLineEdit *filter() const { return m_filter; }
    QTreeView *view() const { return m_view; }

signals:
    void picked(const QModelIndex &first); // the first column of its row

protected:
    bool eventFilter(QObject *object, QEvent *event) override;

private:
    void pick(const QModelIndex &row);

    QLineEdit *m_filter;
    QLabel *m_note;
    QTreeView *m_view;
    QStandardItemModel *m_model;
    QSortFilterProxyModel *m_proxy;
};

class CodeLists : public QObject {
    Q_OBJECT
public:
    explicit CodeLists(QObject *parent = nullptr);

    CodeList *functions() const { return m_functions; }
    CodeList *files() const { return m_files; }
    // Read in the background, once one of the lists is seen.
    void setProgram(const QString &elf);
    // Whether a list is in sight. A dock behind another tab counts as visible for QWidget.
    void setSeen(CodeList *list, bool seen);

signals:
    // The file as the ELF has it, line 0 for just the file, and the name to point out.
    void placeRequested(const QString &file, int line, const QString &name);
    void message(const QString &text);

private:
    void load();
    void fill(const probe::CodeIndex &index);

    CodeList *m_functions, *m_files;
    QString m_elf;
    QSet<CodeList *> m_seen;
    bool m_wanted = false; // to be read when seen
    std::future<probe::CodeIndex> m_loading;
    QTimer m_timer;
};
