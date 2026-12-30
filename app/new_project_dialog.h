// Asks for what a new project needs: the programs, the connection and the chip.
#pragma once
#include "app/packs.h"
#include "probe/connection.h"

#include <QDialog>
#include <functional>
#include <optional>

class ProbeBox;
class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;

class NewProjectDialog : public QDialog {
    Q_OBJECT
public:
    struct Setup {
        QString elf;
        QStringList others; // bootloaders and the like
        probe::Endpoint::Kind kind = probe::Endpoint::Kind::CmsisDap;
        QString probe, probeName; // empty for the only one
        QString gdbServer;
        int swdHz = 0;
        int core = 0;
        std::optional<Chip> chip;
        QString svd;  // empty for that of the pack
        QString file; // the project itself
        bool keep = true; // what is remembered for the program from before
    };

    // `known` tells whether something is remembered for an ELF.
    NewProjectDialog(const Setup &start, const std::vector<std::pair<QString, int>> &clocks, std::function<bool(const QString &)> known, QWidget *parent = nullptr);

    Setup setup() const;
    void accept() override; // only if it can be opened
    void setChip(const std::optional<Chip> &chip);
    void setElf(const QString &path);
    void addOther(const QString &path);

private:
    QString suggested() const;
    void update();
    void fail(const QString &text, QWidget *where);

    std::function<bool(const QString &)> m_known;
    QLineEdit *m_elf, *m_address, *m_svd, *m_file;
    QListWidget *m_others;
    QComboBox *m_kind, *m_clock, *m_core;
    ProbeBox *m_probe;
    QLabel *m_chipText, *m_note;
    QCheckBox *m_keep;
    std::optional<Chip> m_chip;
    QString m_offered; // the name of the project, which follows the ELF until the user gives one
};
