#include "app/new_project_dialog.h"
#include "app/chip_dialog.h"
#include "app/probe_box.h"
#include "probe/variables.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QVBoxLayout>

using Kind = probe::Endpoint::Kind;

static QString native(const QString &path) { return QDir::toNativeSeparators(path); }
static QString path(const QLineEdit *edit)
{
    const QString text = QDir::fromNativeSeparators(edit->text().trimmed());
    return text.isEmpty() ? text : QDir::cleanPath(QFileInfo(text).absoluteFilePath());
}
static QString elfFilter() { return NewProjectDialog::tr("Firmware (*.elf *.axf *.out);;All files (*)"); }

NewProjectDialog::NewProjectDialog(const Setup &start, const std::vector<std::pair<QString, int>> &clocks, std::function<bool(const QString &)> known, QWidget *parent)
    : QDialog(parent), m_known(std::move(known))
{
    setWindowTitle(tr("New project"));
    const auto edit = [](const char *name) {
        auto *e = new QLineEdit;
        e->setObjectName(QLatin1String(name));
        e->setMinimumWidth(380);
        return e;
    };
    const auto button = [](const QString &text) {
        auto *b = new QPushButton(text);
        b->setAutoDefault(false);
        return b;
    };
    const auto row = [](std::initializer_list<QWidget *> widgets) {
        auto *r = new QHBoxLayout;
        for (auto *w : widgets)
            r->addWidget(w, qobject_cast<QLineEdit *>(w) || qobject_cast<QLabel *>(w) || qobject_cast<QListWidget *>(w) ? 1 : 0);
        return r;
    };
    m_elf = edit("newElf");
    m_others = new QListWidget;
    m_others->setObjectName(QStringLiteral("newOthers"));
    m_others->setMaximumHeight(fontMetrics().height() * 5);
    m_others->setToolTip(tr("Such as bootloaders. The source view then follows into them too"));
    m_kind = new QComboBox;
    m_kind->setObjectName(QStringLiteral("newKind"));
    m_kind->addItem(tr("CMSIS-DAP probe"), int(Kind::CmsisDap));
    m_kind->addItem(tr("J-Link"), int(Kind::JLink));
    m_kind->addItem(tr("GDB server"), int(Kind::GdbServer));
    m_kind->addItem(tr("Espressif USB JTAG"), int(Kind::EspJtag));
    m_probe = new ProbeBox(nullptr, false);
    m_address = edit("newAddress");
    m_address->setPlaceholderText(tr("host:port"));
    m_clock = new QComboBox;
    m_clock->setObjectName(QStringLiteral("newClock"));
    for (const auto &[text, hz] : clocks)
        m_clock->addItem(text, hz);
    m_chipText = new QLabel;
    m_chipText->setObjectName(QStringLiteral("newChip"));
    m_svd = edit("newSvd");
    m_svd->setPlaceholderText(tr("Optional. Without it, the registers come from the chip's CMSIS pack"));
    m_file = edit("newFile");
    m_keep = new QCheckBox(tr("Keep the breakpoints, watches and expressions that are remembered for this program"));
    m_keep->setObjectName(QStringLiteral("newKeep"));
    m_keep->setChecked(start.keep);
    m_note = new QLabel;
    m_note->setObjectName(QStringLiteral("newNote"));
    m_note->setWordWrap(true);
    m_note->hide();

    auto *elf = button(tr("Browse…")), *add = button(tr("Add…")), *remove = button(tr("Remove")), *chip = button(tr("Choose…")), *noChip = button(tr("Clear")),
         *svd = button(tr("Browse…")), *file = button(tr("Browse…"));
    auto *side = new QVBoxLayout;
    side->addWidget(add);
    side->addWidget(remove);
    side->addStretch();
    auto *others = new QHBoxLayout;
    others->addWidget(m_others, 1);
    others->addLayout(side);
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->addRow(tr("Program (ELF)"), row({m_elf, elf}));
    form->addRow(tr("Other programs"), others);
    form->addRow(tr("Connect with"), row({m_kind, m_probe, m_address}));
    m_core = new QComboBox;
    m_core->setObjectName(QStringLiteral("newCore"));
    for (int i = 0; i < 4; i++)
        m_core->addItem(tr("Core %1").arg(i), i);
    m_core->setToolTip(tr("Which core of a chip with several runs this program"));
    form->addRow(tr("SWD clock"), row({m_clock, m_core}));
    form->addRow(tr("Chip"), row({m_chipText, chip, noChip}));
    form->addRow(tr("SVD file"), row({m_svd, svd}));
    form->addRow(tr("Save the project as"), row({m_file, file}));
    form->addRow(QString(), m_keep);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("Create"));
    auto *layout = new QVBoxLayout(this);
    layout->addLayout(form);
    layout->addWidget(m_note);
    layout->addStretch();
    layout->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::accepted, this, &NewProjectDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_elf, &QLineEdit::textChanged, this, &NewProjectDialog::update);
    connect(m_kind, &QComboBox::currentIndexChanged, this, &NewProjectDialog::update);
    const auto near = [this] { return QFileInfo(m_elf->text().isEmpty() ? QDir::homePath() + QLatin1Char('/') : path(m_elf)).path(); };
    connect(elf, &QPushButton::clicked, this, [=, this] {
        if (const QString p = QFileDialog::getOpenFileName(this, tr("Program of the project"), near(), elfFilter()); !p.isEmpty())
            setElf(p);
    });
    connect(add, &QPushButton::clicked, this, [=, this] {
        for (const QString &p : QFileDialog::getOpenFileNames(this, tr("Other programs on the chip"), near(), elfFilter()))
            addOther(p);
    });
    connect(remove, &QPushButton::clicked, this, [this] { delete m_others->currentItem(); });
    connect(chip, &QPushButton::clicked, this, [this] {
        ChipDialog dialog(m_chip ? m_chip->name : QString(), this);
        if (dialog.exec() == QDialog::Accepted && dialog.chip())
            setChip(dialog.chip());
    });
    connect(noChip, &QPushButton::clicked, this, [this] { setChip({}); });
    connect(svd, &QPushButton::clicked, this, [=, this] {
        if (const QString p = QFileDialog::getOpenFileName(this, tr("Description of the chip's registers"), near(), tr("CMSIS-SVD (*.svd *.xml);;All files (*)")); !p.isEmpty())
            m_svd->setText(native(p));
    });
    connect(file, &QPushButton::clicked, this, [=, this] {
        QFileDialog dialog(this, tr("Save the project as"), m_file->text().isEmpty() ? near() : QFileInfo(path(m_file)).path(), tr("Projects (*.bmdebug);;All files (*)"));
        dialog.setAcceptMode(QFileDialog::AcceptSave);
        dialog.setOption(QFileDialog::DontConfirmOverwrite); // accept() asks
        dialog.setDefaultSuffix(QStringLiteral("bmdebug"));
        dialog.selectFile(QFileInfo(path(m_file)).fileName());
        if (dialog.exec() == QDialog::Accepted && !dialog.selectedFiles().isEmpty())
            m_file->setText(native(dialog.selectedFiles().first()));
    });

    m_kind->setCurrentIndex(std::max(0, m_kind->findData(int(start.kind))));
    m_address->setText(start.gdbServer);
    m_clock->setCurrentIndex(std::max(0, m_clock->findData(start.swdHz)));
    m_core->setCurrentIndex(std::max(0, m_core->findData(start.core)));
    m_svd->setText(native(start.svd));
    for (const QString &p : start.others)
        addOther(p);
    setChip(start.chip);
    setElf(start.elf);
    update();
}

void NewProjectDialog::setElf(const QString &p) { m_elf->setText(native(p)); }

void NewProjectDialog::addOther(const QString &p)
{
    const QString full = native(QDir::cleanPath(QFileInfo(p).absoluteFilePath()));
    if (m_others->findItems(full, Qt::MatchExactly).isEmpty())
        m_others->addItem(full);
}

void NewProjectDialog::setChip(const std::optional<Chip> &chip)
{
    m_chip = chip;
    m_chipText->setText(!chip ? tr("Not chosen. Only needed to program its flash and for its registers")
                        : chip->vendor.isEmpty() ? chip->name : QStringLiteral("%1  –  %2").arg(chip->name, chip->vendor));
}

QString NewProjectDialog::suggested() const
{
    const QFileInfo elf(path(m_elf));
    return m_elf->text().trimmed().isEmpty() ? QString() : elf.path() + QLatin1Char('/') + elf.completeBaseName() + QStringLiteral(".bmdebug");
}

void NewProjectDialog::update()
{
    const auto kind = Kind(m_kind->currentData().toInt());
    const bool server = kind == Kind::GdbServer;
    if (!server)
        m_probe->setKind(kind);
    m_probe->setVisible(!server);
    m_address->setVisible(server);
    m_clock->setEnabled(!server);
    m_core->setEnabled(!server);
    if (const QString name = native(suggested()); m_file->text().isEmpty() || m_file->text() == m_offered)
        m_file->setText(m_offered = name);
    m_keep->setVisible(m_known(path(m_elf)));
    m_note->hide();
}

NewProjectDialog::Setup NewProjectDialog::setup() const
{
    Setup s;
    s.elf = path(m_elf);
    for (int i = 0; i < m_others->count(); i++)
        if (const QString p = QDir::fromNativeSeparators(m_others->item(i)->text()); p != s.elf)
            s.others << p;
    s.kind = Kind(m_kind->currentData().toInt());
    if (s.kind != Kind::GdbServer) {
        s.probe = QString::fromStdString(m_probe->id());
        s.probeName = m_probe->name();
    }
    s.gdbServer = m_address->text().trimmed();
    s.swdHz = m_clock->currentData().toInt();
    s.core = m_core->currentData().toInt();
    s.chip = m_chip;
    s.svd = path(m_svd);
    s.file = path(m_file);
    if (!s.file.isEmpty() && QFileInfo(s.file).suffix().isEmpty())
        s.file += QStringLiteral(".bmdebug");
    s.keep = m_keep->isChecked();
    return s;
}

void NewProjectDialog::fail(const QString &text, QWidget *where)
{
    m_note->setText(QStringLiteral("⚠ ") + text);
    m_note->show();
    where->setFocus();
}

void NewProjectDialog::accept()
{
    const Setup s = setup();
    if (s.elf.isEmpty())
        return fail(tr("Choose the program's ELF."), m_elf);
    for (const QString &p : QStringList{s.elf} + s.others)
        try {
            (void)probe::readProgram(p.toStdString());
        } catch (const std::exception &e) {
            return fail(tr("%1: %2").arg(native(p), QString::fromLocal8Bit(e.what())), p == s.elf ? static_cast<QWidget *>(m_elf) : m_others);
        }
    if (s.kind == Kind::GdbServer && s.gdbServer.isEmpty())
        return fail(tr("Give the address of the GDB server, such as localhost:3333."), m_address);
    if (!s.svd.isEmpty() && !QFileInfo(s.svd).isFile())
        return fail(tr("%1 is not there.").arg(native(s.svd)), m_svd);
    if (s.file.isEmpty())
        return fail(tr("Choose where to save the project."), m_file);
    if (!QFileInfo(QFileInfo(s.file).path()).isDir())
        return fail(tr("The folder %1 is not there.").arg(native(QFileInfo(s.file).path())), m_file);
    if (s.file == s.elf || s.others.contains(s.file) || s.file == s.svd)
        return fail(tr("The project needs a file of its own."), m_file);
    if (QFileInfo::exists(s.file)) {
        QMessageBox box(QMessageBox::Question, tr("Replace the file?"), tr("%1 is there already. Replace it?").arg(native(s.file)), QMessageBox::Yes | QMessageBox::No, this);
        box.setDefaultButton(QMessageBox::No);
        if (box.exec() != QMessageBox::Yes)
            return m_file->setFocus();
    }
    QDialog::accept();
}
