// A tree of a chip's peripheral registers and their fields, with live values that can be changed.
#pragma once
#include "app/registers.h"
#include "probe/core_file.h"
#include "probe/values.h"

#include <QAbstractItemModel>
#include <QSet>
#include <QStringList>
#include <QWidget>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

class QLabel;
class QLineEdit;
class QPushButton;
class QSortFilterProxyModel;
class QTreeView;

// What to write. For a field, the rest of the register is read first and kept.
struct RegisterEdit {
    RegisterMap::Register to;
    std::optional<RegisterMap::Field> field;
    uint32_t value = 0;
};

class RegisterModel : public QAbstractItemModel {
    Q_OBJECT
public:
    enum Column { Name, Value, Description, Columns };
    using QAbstractItemModel::QAbstractItemModel;

    void setMap(std::shared_ptr<const RegisterMap> map);
    const RegisterMap *map() const { return m_map.get(); }
    std::shared_ptr<const RegisterMap> sharedMap() const { return m_map; }
    void setLive(bool live);
    // The register that a row is or belongs to. Null for a peripheral.
    const RegisterMap::Register *registerAt(const QModelIndex &index) const;
    QModelIndex indexOf(const QString &peripheral, const QString &name = {}, const QString &field = {}) const;

    // Whether to read it without being asked: not if that may change something, or show nothing.
    bool polled(const RegisterMap::Register &r) const;
    void setPolled(const RegisterMap::Register &r, bool on); // for those that may
    static bool mayChange(const RegisterMap::Register &r);
    // Peripherals that are only read on request, because that can hang the chip.
    void setRisky(const QStringList &peripherals);
    QStringList risky() const { return m_riskyNames; }
    bool onRequest(const RegisterMap::Register &r) const { return mayChange(r) || m_risky.contains(r.address); }
    // Peripherals that are ticked: snapshots hold their registers.
    void setKept(const QStringList &peripherals);
    QStringList kept() const { return m_kept; }
    const QSet<uint32_t> &polledByHand() const { return m_polled; }
    // What a snapshot reads for these: what is polled if it is in view.
    static std::vector<probe::RegisterGroup> groups(const RegisterMap &map, const QStringList &kept, const QStringList &risky, const QSet<uint32_t> &polledByHand);
    // The values are from a snapshot, so reading them is harmless, but not all are there.
    void setRecorded(bool recorded);
    bool recorded() const { return m_recorded; }
    bool known(uint32_t address) const { return m_values.contains(address); } // read, or tried
    QStringList peripheralsAt(uint32_t address) const;
    void setValue(uint32_t address, std::optional<uint32_t> value); // none: it cannot be read

    QModelIndex index(int row, int column, const QModelIndex &parent = {}) const override;
    QModelIndex parent(const QModelIndex &index) const override;
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex & = {}) const override { return Columns; }
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    bool setData(const QModelIndex &index, const QVariant &value, int role = Qt::EditRole) override;

signals:
    void edited(const RegisterEdit &edit);
    void keptChanged();
    void message(const QString &text);

private:
    struct Place {
        int peripheral = -1, reg = -1, field = -1;
    };
    struct State {
        std::optional<uint32_t> value;
        bool changed = false; // when it was last read
    };
    Place place(const QModelIndex &index) const;
    QString valueText(const Place &p) const;

    std::shared_ptr<const RegisterMap> m_map;
    std::unordered_map<uint32_t, State> m_values; // by address
    QSet<uint32_t> m_polled, m_risky; // addresses
    QStringList m_kept, m_riskyNames;
    bool canKeep(int peripheral) const; // it has something to read without being asked
    bool m_live = false, m_recorded = false;
};

class RegisterPanel : public QWidget {
    Q_OBJECT
public:
    explicit RegisterPanel(QWidget *parent = nullptr);

    void setMap(std::shared_ptr<const RegisterMap> map);
    void setNote(const QString &text, bool choose); // instead of registers; with a button to choose the chip
    void setLive(bool live) { m_model->setLive(live); }

    // Registers in view: whole words, and those that have to be read as a byte or a half word.
    void addWords(std::vector<uint32_t> &words) const;
    std::vector<std::pair<uint32_t, uint32_t>> small() const; // address and size
    void showValues(const probe::Snapshot &snapshot);
    std::vector<uint32_t> untried() const; // whole words in view that were not read so far

    RegisterModel *model() const { return m_model; }
    QTreeView *tree() const { return m_tree; }
    QLineEdit *filter() const { return m_filterText; }
    QLabel *note() const { return m_note; }
    QModelIndex shown(const QModelIndex &source) const; // in the tree

signals:
    void chooseChip();
    void chooseSvd();
    void readRequested(uint32_t address, uint32_t size); // once

private:
    std::vector<const RegisterMap::Register *> visible() const;
    void showMenu(const QPoint &pos);

    RegisterModel *m_model;
    QSortFilterProxyModel *m_filter;
    QLineEdit *m_filterText;
    QTreeView *m_tree;
    QLabel *m_note;
    QPushButton *m_choose, *m_svd;
};
