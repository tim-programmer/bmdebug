// Tree of an ELF's variables, with structs, arrays and what pointers lead to filled in on demand.
#pragma once
#include "probe/values.h"
#include "probe/variables.h"

#include <QHash>
#include <QSortFilterProxyModel>
#include <QSet>
#include <QStandardItemModel>
#include <vector>

class VariableModel : public QStandardItemModel {
    Q_OBJECT
public:
    enum Role { EntryRole = Qt::UserRole + 1, PathRole, ChoicesRole, BreakableRole };
    enum Column { Name, Value, Type, Address, Columns };

    using QStandardItemModel::QStandardItemModel;

    // `program` must outlive its use here.
    void setProgram(const probe::Program *program, std::vector<probe::Node> nodes);
    // Shows exactly these variables as ticked, each with its colour.
    void setMarked(const std::vector<probe::Variable> &variables, const std::vector<QColor> &colors);

    // Applies to all that is inside these variables too.
    void setHexadecimal(const QStringList &paths);
    bool isHexadecimal(QString path) const;
    bool isLive() const { return m_live; }
    void setLive(bool live); // if not, values are grey and cannot be edited

    // For entries, as EntryRole has them.
    void addWords(const std::vector<int> &entries, std::vector<uint32_t> &words) const;
    void showValues(const std::vector<int> &entries, const probe::Snapshot &snapshot);

    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    // Takes a new value from an editor and passes it on as edited(), if it makes sense. The
    // text shown changes once the value has been read back.
    bool setData(const QModelIndex &index, const QVariant &value, int role = Qt::EditRole) override;
    bool hasChildren(const QModelIndex &parent = {}) const override;
    bool canFetchMore(const QModelIndex &parent) const override;
    void fetchMore(const QModelIndex &parent) override;

    // Collapsed ancestors of loaded items whose path contains `text`.
    QList<QPersistentModelIndex> ancestorsOfMatches(const QString &text) const;

signals:
    void toggled(const probe::Variable &variable, bool on);
    void edited(const probe::Edit &edit);
    void message(const QString &text);

private:
    struct Entry {
        probe::Node node;
        uint32_t first, count; // range of children
        bool loaded, group;    // group: a stretch of a long array
        QStandardItem *value = nullptr, *address = nullptr;
        uint32_t text = 0; // where its string was last seen
    };

    const Entry *entry(const QModelIndex &index) const;
    void load(QStandardItem *item);
    uint32_t countOf(const probe::Node &node) const; // of children, also of a pointer
    void add(QStandardItem *parent, Entry entry);
    void mark(QStandardItem *item, const QColor &color);

    const probe::Program *m_program = nullptr;
    std::vector<Entry> m_entries;
    QHash<QString, QStandardItem *> m_items; // those without children, by key()
    QSet<QString> m_hex;
    bool m_live = false;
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
