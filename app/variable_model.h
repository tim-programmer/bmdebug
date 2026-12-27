// Tree of an ELF's variables, with structs and arrays filled in on demand.
#pragma once
#include "probe/variables.h"

#include <QHash>
#include <QSortFilterProxyModel>
#include <QStandardItemModel>
#include <vector>

class VariableModel : public QStandardItemModel {
    Q_OBJECT
public:
    enum Role { EntryRole = Qt::UserRole + 1, PathRole };

    using QStandardItemModel::QStandardItemModel;

    // `program` must outlive its use here.
    void setProgram(const probe::Program *program);
    // Shows exactly these variables as ticked, each with its colour.
    void setMarked(const std::vector<probe::Variable> &variables, const std::vector<QColor> &colors);

    bool hasChildren(const QModelIndex &parent = {}) const override;
    bool canFetchMore(const QModelIndex &parent) const override;
    void fetchMore(const QModelIndex &parent) override;

    // Collapsed ancestors of loaded items whose path contains `text`.
    QList<QPersistentModelIndex> ancestorsOfMatches(const QString &text) const;

signals:
    void toggled(const probe::Variable &variable, bool on);

private:
    struct Entry {
        probe::Node node;
        uint32_t first, count; // range of children
        bool loaded, group;    // group: a stretch of a long array
    };

    const Entry *entry(const QModelIndex &index) const;
    void load(QStandardItem *item);
    void add(QStandardItem *parent, Entry entry);
    void mark(QStandardItem *item, const QColor &color);

    const probe::Program *m_program = nullptr;
    std::vector<Entry> m_entries;
    QHash<QString, QStandardItem *> m_items; // plottable ones, by key()
    QHash<QString, QColor> m_marked;
    bool m_updating = false;

    void changed(QStandardItem *item);
    static QString key(const probe::Variable &v);
};

// Sorts the variables, but keeps struct members and array elements in memory order.
class VariableFilter : public QSortFilterProxyModel {
public:
    using QSortFilterProxyModel::QSortFilterProxyModel;

protected:
    bool lessThan(const QModelIndex &a, const QModelIndex &b) const override;
};
