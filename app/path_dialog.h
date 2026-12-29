// Edits where to look for source files that have moved since the ELF was built.
#pragma once
#include "app/path_map.h"

#include <QDialog>

class QLabel;
class QPushButton;
class QTableWidget;
class QTreeWidget;

class PathDialog : public QDialog {
    Q_OBJECT
public:
    // `files` as the ELF has them.
    PathDialog(const std::vector<PathMap::Rule> &rules, const QString &elf, const QStringList &files, QWidget *parent = nullptr);

    std::vector<PathMap::Rule> rules() const;
    void addRule(const PathMap::Rule &rule);
    QTableWidget *table() const { return m_table; }
    QTreeWidget *missing() const { return m_missing; } // folders with files that were not found
    // Says that the files of the current row are in this folder. If it is another one of those that
    // the files are in, such as the project's, changes the row to fit.
    void setFolder(const QString &folder);
    QPushButton *useSuggestion() const { return m_use; }
    QLabel *hint() const { return m_hint; } // on the current row
    QLabel *summary() const { return m_summary; }

private:
    void update();
    void browse();
    void updateHint();
    void suggest();

    const QString m_elf;
    QStringList m_files;
    std::vector<PathMap::Rule> m_others; // for other programs, which are kept but not shown
    bool m_filling = false;
    QTableWidget *m_table;
    QTreeWidget *m_missing;
    QLabel *m_summary, *m_hint, *m_suggestion;
    QPushButton *m_use;
    std::vector<PathMap::Rule> m_suggested;
};
