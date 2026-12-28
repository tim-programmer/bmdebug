// Edits where to look for source files that have moved since the ELF was built.
#pragma once
#include "app/path_map.h"

#include <QDialog>

class QLabel;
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
    QLabel *summary() const { return m_summary; }

private:
    void update();
    void browse();

    const QString m_elf;
    QStringList m_files;
    std::vector<PathMap::Rule> m_others; // for other programs, which are kept but not shown
    bool m_filling = false;
    QTableWidget *m_table;
    QTreeWidget *m_missing;
    QLabel *m_summary;
};
