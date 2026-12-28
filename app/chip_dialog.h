// Asks which chip to program, out of those in the installed CMSIS packs.
#pragma once
#include "app/packs.h"

#include <QDialog>
#include <optional>

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;

class ChipDialog : public QDialog {
    Q_OBJECT
public:
    explicit ChipDialog(const QString &selected, QWidget *parent = nullptr);

    std::optional<Chip> chip() const;
    bool addPack(const QString &path); // and remembers it. False if it is not usable
    QListWidget *list() const { return m_list; }
    QLineEdit *filter() const { return m_filter; }

private:
    void fill();

    std::vector<Chip> m_chips;
    QString m_selected;
    QLineEdit *m_filter;
    QListWidget *m_list;
    QLabel *m_note;
    QPushButton *m_ok;
};
