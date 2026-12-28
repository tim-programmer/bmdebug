#include "app/chip_dialog.h"

#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSettings>
#include <QVBoxLayout>
#include <algorithm>

ChipDialog::ChipDialog(const QString &selected, QWidget *parent) : QDialog(parent), m_selected(selected)
{
    setWindowTitle(tr("Chip"));
    resize(520, 420);
    auto *intro = new QLabel(tr("Which chip is on the board? The way to program its flash comes from the chip maker's CMSIS pack."));
    intro->setWordWrap(true);
    m_filter = new QLineEdit;
    m_filter->setPlaceholderText(tr("Filter, e.g. MCXN947"));
    m_filter->setClearButtonEnabled(true);
    m_list = new QListWidget;
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_note->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto *open = new QPushButton(tr("Open a pack…"));
    open->setAutoDefault(false);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    m_ok = buttons->button(QDialogButtonBox::Ok);
    auto *row = new QHBoxLayout;
    row->addWidget(open);
    row->addStretch();
    row->addWidget(buttons);
    auto *layout = new QVBoxLayout(this);
    layout->addWidget(intro);
    layout->addWidget(m_filter);
    layout->addWidget(m_list, 1);
    layout->addWidget(m_note);
    layout->addLayout(row);

    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_list, &QListWidget::itemActivated, this, &QDialog::accept);
    connect(m_list, &QListWidget::currentRowChanged, this, [this](int current) { m_ok->setEnabled(current >= 0); });
    connect(m_filter, &QLineEdit::textChanged, this, &ChipDialog::fill);
    connect(open, &QPushButton::clicked, this, [this] {
        const QString path = QFileDialog::getOpenFileName(this, tr("Open a CMSIS pack"), {}, tr("CMSIS packs (*.pack);;All files (*)"));
        if (!path.isEmpty())
            addPack(path);
    });

    QStringList bad;
    for (const QString &pack : findPacks(QSettings().value(QStringLiteral("packs")).toStringList()))
        try {
            const auto chips = chipsIn(pack);
            m_chips.insert(m_chips.end(), chips.begin(), chips.end());
        } catch (const std::exception &e) {
            bad << QString::fromLocal8Bit(e.what());
        }
    m_note->setText(!bad.isEmpty() ? bad.join(QLatin1Char('\n'))
                    : tr("Not in the list? Open a .pack file from the chip maker, or install one with pyOCD:\n"
                         "pyocd pack install PART"));
    fill();
}

bool ChipDialog::addPack(const QString &path)
{
    try {
        const auto chips = chipsIn(path);
        if (chips.empty())
            throw std::runtime_error(tr("There are no chips in %1").arg(QFileInfo(path).fileName()).toLocal8Bit().toStdString());
        std::erase_if(m_chips, [&](const Chip &c) { return c.pack == path; });
        m_chips.insert(m_chips.end(), chips.begin(), chips.end());
        m_selected = chips.front().name;
    } catch (const std::exception &e) {
        m_note->setText(QString::fromLocal8Bit(e.what()));
        return false;
    }
    QStringList packs = QSettings().value(QStringLiteral("packs")).toStringList();
    if (!packs.contains(path))
        QSettings().setValue(QStringLiteral("packs"), packs << path);
    m_filter->clear();
    fill();
    return true;
}

void ChipDialog::fill()
{
    m_list->clear();
    for (size_t i = 0; i < m_chips.size(); i++) {
        const Chip &c = m_chips[i];
        const QString text = c.vendor.isEmpty() ? c.name : QStringLiteral("%1  –  %2").arg(c.name, c.vendor);
        if (!text.contains(m_filter->text().trimmed(), Qt::CaseInsensitive))
            continue;
        auto *item = new QListWidgetItem(text, m_list);
        item->setData(Qt::UserRole, int(i));
        item->setToolTip(c.pack);
        if (c.name == m_selected)
            m_list->setCurrentItem(item);
    }
    if (m_list->currentRow() < 0 && m_list->count() == 1)
        m_list->setCurrentRow(0);
    m_ok->setEnabled(m_list->currentRow() >= 0);
}

std::optional<Chip> ChipDialog::chip() const
{
    const auto *item = m_list->currentItem();
    return item ? std::optional(m_chips[size_t(item->data(Qt::UserRole).toInt())]) : std::nullopt;
}
