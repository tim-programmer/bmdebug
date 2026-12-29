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
    resize(860, 640);
    auto *intro = new QLabel(tr("<p>The ELF names each source file by where it was when the program was built. If that was on another computer, in a "
                                "container or under WSL, say here where the files are now:</p>"
                                "<ol><li>Double-click a folder in the list at the bottom.</li>"
                                "<li>Choose the folder that has these files now. The project's main folder will do as well.</li>"
                                "<li>Look at <i>Files found</i>. It should not be 0.</li></ol>"
                                "<p>A line also covers all the folders below it, so one is often enough. Example: "
                                "<code>/home/me/firmware</code> is now <code>%1</code></p>")
                                 .arg(QStringLiteral("\\\\wsl.localhost\\Ubuntu\\home\\me\\firmware")));
    m_suggestion = new QLabel;
    m_suggestion->setWordWrap(true);
    m_suggestion->setTextFormat(Qt::PlainText);
    m_use = new QPushButton(tr("Use this"));
    m_use->setAutoDefault(false);
    auto *suggestion = new QHBoxLayout;
    suggestion->addWidget(m_suggestion, 1);
    suggestion->addWidget(m_use);
    m_hint = new QLabel;
    m_hint->setWordWrap(true);
    m_hint->setTextFormat(Qt::PlainText);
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
    layout->addLayout(suggestion);
    layout->addWidget(m_table, 2);
    layout->addLayout(row);
    layout->addWidget(m_hint);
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
    connect(m_table, &QTableWidget::currentCellChanged, this, [this] { updateHint(); });
    connect(m_use, &QPushButton::clicked, this, [this] {
        for (const auto &r : std::exchange(m_suggested, {}))
            addRule(r);
        suggest();
    });

    for (const auto &r : rules)
        r.elf.isEmpty() || r.elf == m_elf ? addRule(r) : m_others.push_back(r);
    update();
    suggest();
}

void PathDialog::suggest()
{
    m_suggested = PathMap::suggest(m_files, m_elf, rules());
    QStringList lines;
    for (const auto &r : m_suggested)
        lines << tr("%1  is now  %2").arg(r.from, QDir::toNativeSeparators(r.to));
    m_suggestion->setText(tr("Some of the missing files are near the ELF:") + QLatin1Char('\n') + lines.join(QLatin1Char('\n')));
    m_suggestion->setVisible(!lines.isEmpty());
    m_use->setVisible(!lines.isEmpty());
}

// Says what is wrong with a line that finds nothing.
void PathDialog::updateHint()
{
    const int row = m_table->currentRow();
    m_hint->clear();
    if (row < 0 || !m_table->item(row, From) || !m_table->item(row, To) || !m_table->item(row, Files) || m_files.isEmpty())
        return;
    const QString from = m_table->item(row, From)->text().trimmed(), to = m_table->item(row, To)->text().trimmed();
    if (m_table->item(row, Files)->text().toInt() > 0)
        return;
    if (from.isEmpty()) {
        m_hint->setText(tr("⚠ Enter a folder as the ELF has it, such as one from the list below"));
    } else if (to.isEmpty()) {
        m_hint->setText(tr("⚠ Press “Choose folder…” to say where the files of %1 are now").arg(from));
    } else {
        const PathMap map({{from, to, {}}}, m_elf);
        const auto file = std::find_if(m_files.begin(), m_files.end(), [&](const QString &f) { return map.ruleFor(f); });
        if (file == m_files.end())
            m_hint->setText(tr("⚠ No source file in the ELF has a path that starts with %1, or they are all found without this line").arg(from));
        else if (!QFileInfo(to).isDir() && !to.startsWith(QLatin1Char('~')))
            m_hint->setText(tr("⚠ There is no folder %1").arg(to));
        else if (const QString path = map.local(*file); QFileInfo::exists(path))
            m_hint->setText(tr("Another line finds these files already"));
        else
            m_hint->setText(tr("⚠ Nothing found. For instance, this file is not there: %1").arg(QDir::toNativeSeparators(path)));
    }
}

void PathDialog::setFolder(const QString &folder)
{
    const int row = m_table->currentRow();
    if (row < 0)
        return;
    QString from = m_table->item(row, From)->text(), to = folder;
    const PathMap map({{from, folder, {}}}, m_elf);
    QStringList inside;
    for (const QString &f : std::as_const(m_files))
        if (map.ruleFor(f))
            inside << f;
    if (std::none_of(inside.begin(), inside.end(), [&](const QString &f) { return QFileInfo::exists(map.local(f)); }))
        for (const QString &f : std::as_const(inside)) {
            const auto local = PathMap::findIn(folder, f);
            if (const auto rule = local ? PathMap::learn(f, *local) : std::nullopt) {
                from = rule->from;
                to = rule->to;
                break;
            }
        }
    m_filling = true;
    m_table->item(row, From)->setText(from);
    m_filling = false;
    m_table->item(row, To)->setText(to);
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
        setFolder(folder);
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
    updateHint();
}
