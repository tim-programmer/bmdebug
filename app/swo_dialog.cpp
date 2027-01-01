#include "app/swo_dialog.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFontDatabase>
#include <QFormLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QVBoxLayout>

SwoSettings SwoSettings::load()
{
    const QSettings s;
    SwoSettings r;
    r.on = s.value(QStringLiteral("swo")).toBool();
    r.baud = s.value(QStringLiteral("swoBaud"), r.baud).toUInt();
    r.byHand = s.value(QStringLiteral("swoByHand")).toBool();
    r.writes = s.value(QStringLiteral("swoWrites")).toString();
    r.traceMHz = s.value(QStringLiteral("swoTraceMHz")).toDouble();
    return r;
}

void SwoSettings::save() const
{
    QSettings s;
    s.setValue(QStringLiteral("swo"), on);
    s.setValue(QStringLiteral("swoBaud"), baud);
    s.setValue(QStringLiteral("swoByHand"), byHand);
    s.setValue(QStringLiteral("swoWrites"), writes);
    s.setValue(QStringLiteral("swoTraceMHz"), traceMHz);
}

probe::SwoConfig SwoSettings::config() const
{
    probe::SwoConfig c;
    c.baud = baud;
    if (byHand) {
        c.writes = probe::parseWrites(writes.toStdString());
        c.traceHz = uint32_t(traceMHz * 1e6 + 0.5);
    }
    return c;
}

SwoDialog::SwoDialog(const SwoSettings &settings, QWidget *parent) : QDialog(parent)
{
    setObjectName(QStringLiteral("swo"));
    setWindowTitle(tr("SWO"));
    m_on = new QCheckBox(tr("Receive what the chip sends through its SWO pin"));
    m_on->setChecked(settings.on);
    auto *about = new QLabel(tr("That is text of the firmware (ITM, in the Terminal), samples for the Profile, and the interrupts in Events. The probe has to support it, "
                                "and the pin has to be connected to it."));
    about->setWordWrap(true);
    m_baud = new QComboBox;
    for (const uint32_t baud : {500'000u, 1'000'000u, 2'000'000u, 4'000'000u, 8'000'000u})
        m_baud->addItem(tr("%1 Mbaud").arg(baud / 1e6), baud);
    if (m_baud->findData(settings.baud) < 0)
        m_baud->addItem(tr("%1 Mbaud").arg(settings.baud / 1e6), settings.baud);
    m_baud->setCurrentIndex(m_baud->findData(settings.baud));
    m_baud->setToolTip(tr("Faster has room for more, if the probe and the wire can take it"));
    m_chip = new QComboBox;
    m_chip->addItem(tr("As is known for the chip"));
    m_chip->addItem(tr("By these registers"));
    m_chip->setToolTip(tr("Each chip has its own way of connecting the pin and the trace clock. The app knows that of the MCX N, the nRF54L series and the nRF52840.\n"
                          "Others may need nothing, or the firmware can do it"));
    m_writes = new QPlainTextEdit(settings.writes);
    m_writes->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_writes->setPlaceholderText(tr("0x40000268 = 0   # one to a line"));
    m_clock = new QDoubleSpinBox;
    m_clock->setRange(0, 1000);
    m_clock->setDecimals(4);
    m_clock->setSuffix(tr(" MHz"));
    m_clock->setSpecialValueText(tr("The same as the core's"));
    m_clock->setValue(settings.traceMHz);
    m_problem = new QLabel;
    m_problem->setWordWrap(true);
    auto *form = new QFormLayout;
    form->addRow(tr("Speed"), m_baud);
    form->addRow(tr("Pin and clock"), m_chip);
    form->addRow(tr("Registers"), m_writes);
    form->addRow(tr("Trace clock"), m_clock);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    m_ok = buttons->button(QDialogButtonBox::Ok);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_chip, &QComboBox::currentIndexChanged, this, &SwoDialog::check);
    connect(m_writes, &QPlainTextEdit::textChanged, this, &SwoDialog::check);
    auto *layout = new QVBoxLayout(this);
    layout->addWidget(m_on);
    layout->addWidget(about);
    layout->addLayout(form);
    layout->addWidget(m_problem);
    layout->addWidget(buttons);
    m_chip->setCurrentIndex(settings.byHand);
    check();
    resize(520, 420);
}

SwoSettings SwoDialog::settings() const
{
    return {m_on->isChecked(), m_baud->currentData().toUInt(), m_chip->currentIndex() == 1, m_writes->toPlainText(), m_clock->value()};
}

void SwoDialog::check()
{
    const bool byHand = m_chip->currentIndex() == 1;
    m_writes->setEnabled(byHand);
    m_clock->setEnabled(byHand);
    QString problem;
    try {
        (void)settings().config();
    } catch (const std::exception &e) {
        problem = QString::fromUtf8(e.what());
    }
    m_problem->setText(problem);
    m_problem->setVisible(!problem.isEmpty());
    m_ok->setEnabled(problem.isEmpty());
}
