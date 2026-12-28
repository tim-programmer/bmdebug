#include "app/path_dialog.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMap>
#include <QPushButton>
#include <QTableWidget>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>

enum Column { From, To, For, Files };

PathDialog::PathDialog(const std::vector<PathMap::Rule> &rules, const QString &elf, const QStringList &files, QWidget *parent)
    : QDialog(parent), m_elf(elf)
{
    for (const QString &file : files)
        m_files << PathMap::tidy(file);
    m_files.removeDuplicates(); // GDB can have several names for a file from Windows
    setWindowTitle(tr("Source paths"));
    resize(860, 520);
    auto *intro = new QLabel(tr("Where source files are now, if the program was built somewhere else, such as on another "
                                "computer, in a container or under WSL. Windows paths work too."));
    intro->setWordWrap(true);
    m_table = new QTableWidget(0, 4);
    m_table->setHorizontalHeaderLabels({tr("Folder in the ELF"), tr("Folder on this computer"), tr("For"), tr("Files found")});
    m_table->horizontalHeader()->setSectionResizeMode(From, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(To, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(For, QHeaderView::ResizeToContents);
    m_table->verticalHeader()->hide();
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_summary = new QLabel;
    m_missing = new QTreeWidget;
    m_missing->setHeaderLabels({tr("Folders in the ELF with files that were not found"), tr("Files")});
    m_missing->setRootIsDecorated(false);
    m_missing->header()->setStretchLastSection(false);
    m_missing->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_missing->setToolTip(tr("Double-click a folder to say where it is"));

    auto *add = new QPushButton(tr("Add"));
    auto *remove = new QPushButton(tr("Remove"));
    auto *choose = new QPushButton(tr("Choose folder…"));
    for (auto *b : {add, remove, choose})
        b->setAutoDefault(false);
    auto *row = new QHBoxLayout;
    row->addWidget(add);
    row->addWidget(remove);
    row->addWidget(choose);
    row->addStretch();
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    auto *layout = new QVBoxLayout(this);
    layout->addWidget(intro);
    layout->addWidget(m_table, 2);
    layout->addLayout(row);
    layout->addWidget(m_summary);
    layout->addWidget(m_missing, 1);
    layout->addWidget(buttons);

    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(add, &QPushButton::clicked, this, [this] {
        const auto *item = m_missing->currentItem();
        addRule({item ? item->text(0) : QString(), {}, m_elf});
        m_table->editItem(m_table->item(m_table->rowCount() - 1, item ? To : From));
    });
    connect(remove, &QPushButton::clicked, this, [this] {
        if (m_table->currentRow() >= 0)
            m_table->removeRow(m_table->currentRow());
        update();
    });
    connect(choose, &QPushButton::clicked, this, &PathDialog::browse);
    connect(m_missing, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) {
        addRule({item->text(0), {}, m_elf});
        browse();
    });
    connect(m_table, &QTableWidget::cellChanged, this, [this] { update(); });

    for (const auto &r : rules)
        r.elf.isEmpty() || r.elf == m_elf ? addRule(r) : m_others.push_back(r);
    update();
}

void PathDialog::addRule(const PathMap::Rule &rule)
{
    m_filling = true;
    const int row = m_table->rowCount();
    m_table->insertRow(row);
    m_table->setItem(row, From, new QTableWidgetItem(rule.from));
    m_table->setItem(row, To, new QTableWidgetItem(rule.to));
    auto *count = new QTableWidgetItem;
    count->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable);
    count->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
    m_table->setItem(row, Files, count);
    auto *scope = new QComboBox;
    scope->addItems({tr("This program"), tr("All programs")});
    scope->setCurrentIndex(rule.elf.isEmpty());
    connect(scope, &QComboBox::currentIndexChanged, this, [this] { update(); });
    m_table->setCellWidget(row, For, scope);
    m_table->setCurrentCell(row, To);
    m_filling = false;
    update();
}

std::vector<PathMap::Rule> PathDialog::rules() const
{
    auto rules = m_others;
    for (int row = 0; row < m_table->rowCount(); row++) {
        const QString from = m_table->item(row, From)->text().trimmed(), to = m_table->item(row, To)->text().trimmed();
        const bool all = static_cast<QComboBox *>(m_table->cellWidget(row, For))->currentIndex() == 1;
        if (!from.isEmpty() && !to.isEmpty())
            rules.push_back({from, to, all ? QString() : m_elf});
    }
    return rules;
}

void PathDialog::browse()
{
    const int row = m_table->currentRow();
    if (row < 0)
        return;
    const QString old = m_table->item(row, To)->text();
    const QString folder = QFileDialog::getExistingDirectory(this, tr("Where is %1 now?").arg(m_table->item(row, From)->text()),
                                                             old.isEmpty() ? QFileInfo(m_elf).path() : old);
    if (!folder.isEmpty())
        m_table->item(row, To)->setText(folder);
}

void PathDialog::update()
{
    if (m_filling)
        return;
    m_filling = true;
    const PathMap map(rules(), m_elf);
    QMap<QString, int> missing;
    std::vector<PathMap::Rule> used;
    int found = 0;
    for (const QString &file : m_files) {
        if (!QFileInfo::exists(map.local(file))) {
            const QString path = PathMap::tidy(file);
            missing[path.contains(QLatin1Char('/')) ? path.section(QLatin1Char('/'), 0, -2) : QStringLiteral(".")]++;
            continue;
        }
        found++;
        if (const auto rule = map.ruleFor(file))
            used.push_back(*rule);
    }
    for (int row = 0; row < m_table->rowCount(); row++) {
        const bool all = static_cast<QComboBox *>(m_table->cellWidget(row, For))->currentIndex() == 1;
        const QString from = PathMap::tidy(m_table->item(row, From)->text());
        const auto n = std::count_if(used.begin(), used.end(), [&](const auto &r) { return r.from == from && r.elf.isEmpty() == all; });
        m_table->item(row, Files)->setText(QString::number(n));
    }
    m_summary->setText(m_files.isEmpty() ? tr("The source files are not known yet. They show up here once GDB has read the program.")
                                         : tr("%1 of %2 source files found").arg(found).arg(m_files.size()));
    m_missing->clear();
    for (auto it = missing.begin(); it != missing.end(); ++it)
        new QTreeWidgetItem(m_missing, {it.key(), QString::number(it.value())});
    m_filling = false;
}
