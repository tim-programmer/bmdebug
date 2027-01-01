// Whether and how to receive what the chip sends through its SWO pin.
#pragma once
#include "probe/swo.h"

#include <QDialog>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPlainTextEdit;
class QPushButton;

struct SwoSettings {
    bool on = false;
    uint32_t baud = 4'000'000;
    bool byHand = false; // rather than what is known of the chip
    QString writes;
    double traceMHz = 0; // 0: not known

    static SwoSettings load();
    void save() const;
    probe::SwoConfig config() const; // the rest of it is up to what is open. Throws if `writes` is wrong
};

class SwoDialog : public QDialog {
    Q_OBJECT
public:
    explicit SwoDialog(const SwoSettings &settings, QWidget *parent = nullptr);
    SwoSettings settings() const;
    QPushButton *okButton() const { return m_ok; }

private:
    void check();

    QCheckBox *m_on;
    QComboBox *m_baud, *m_chip;
    QPlainTextEdit *m_writes;
    QDoubleSpinBox *m_clock;
    QLabel *m_problem;
    QPushButton *m_ok;
};
