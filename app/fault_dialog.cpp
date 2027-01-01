#include "app/fault_dialog.h"

#include <QCheckBox>
#include <QClipboard>
#include <QDialogButtonBox>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QSplitter>
#include <QTreeWidget>
#include <QVBoxLayout>

static QTreeWidget *makeTree(const QStringList &headers)
{
    auto *tree = new QTreeWidget;
    tree->setHeaderLabels(headers);
    tree->setRootIsDecorated(false);
    tree->setUniformRowHeights(true);
    tree->setAlternatingRowColors(true);
    tree->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    return tree;
}

static void fill(QTreeWidget *tree, const std::vector<FaultDialog::Row> &rows)
{
    tree->clear();
    QTreeWidgetItem *last = nullptr;
    for (const auto &r : rows) {
        auto *item = r.part && last ? new QTreeWidgetItem(last) : last = new QTreeWidgetItem(tree);
        item->setText(0, r.name);
        item->setText(1, r.value);
        item->setText(2, r.meaning);
        item->setToolTip(2, r.meaning);
    }
    tree->expandAll();
    for (int c = 0; c < 2; c++)
        tree->resizeColumnToContents(c);
}

FaultDialog::FaultDialog(QWidget *parent) : QDialog(parent)
{
    setObjectName(QStringLiteral("fault"));
    setWindowTitle(tr("The program has faulted"));
    const auto label = [this] {
        auto *l = new QLabel;
        l->setWordWrap(true);
        l->setTextFormat(Qt::PlainText);
        l->setTextInteractionFlags(Qt::TextSelectableByMouse);
        return l;
    };
    m_what = label();
    QFont large = font();
    large.setBold(true);
    large.setPointSizeF(large.pointSizeF() * 1.25);
    m_what->setFont(large);
    m_where = label();
    m_hint = label();
    m_note = label();
    m_faults = makeTree({tr("Fault register"), tr("Value"), tr("Meaning")});
    m_saved = makeTree({tr("Register"), tr("Value"), tr("Points to")});
    m_stack = makeTree({tr("Called from"), tr("Address"), tr("Location")});
    auto *registers = new QSplitter(Qt::Horizontal);
    registers->addWidget(m_faults);
    registers->addWidget(m_saved);
    registers->setStretchFactor(0, 3);
    registers->setStretchFactor(1, 2);
    auto *parts = new QSplitter(Qt::Vertical);
    parts->addWidget(registers);
    parts->addWidget(m_stack);
    parts->setStretchFactor(0, 3);
    parts->setStretchFactor(1, 1);
    m_always = new QCheckBox(tr("Show this when a program faults"));
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    m_code = buttons->addButton(tr("Show the code"), QDialogButtonBox::ActionRole);
    m_halt = buttons->addButton(tr("Halt, to see more"), QDialogButtonBox::ActionRole);
    m_snapshot = buttons->addButton(tr("Save a snapshot…"), QDialogButtonBox::ActionRole);
    auto *copy = buttons->addButton(tr("Copy all"), QDialogButtonBox::ActionRole);
    connect(m_code, &QPushButton::clicked, this, &FaultDialog::showCode);
    connect(m_halt, &QPushButton::clicked, this, &FaultDialog::halt);
    connect(m_snapshot, &QPushButton::clicked, this, &FaultDialog::saveSnapshot);
    connect(copy, &QPushButton::clicked, this, [this] { QGuiApplication::clipboard()->setText(text()); });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    auto *layout = new QVBoxLayout(this);
    for (auto *l : {m_what, m_where, m_hint, m_note})
        layout->addWidget(l);
    layout->addWidget(parts, 1);
    layout->addWidget(m_always);
    layout->addWidget(buttons);
    resize(900, 560);
}

void FaultDialog::show(const Content &content)
{
    m_content = content;
    m_what->setText(content.what);
    for (const auto &[l, text] : {std::pair{m_where, content.where}, {m_hint, content.hint}, {m_note, content.note}}) {
        l->setText(text);
        l->setVisible(!text.isEmpty());
    }
    fill(m_faults, content.faults);
    fill(m_saved, content.saved);
    fill(m_stack, content.stack);
    m_saved->setVisible(!content.saved.empty());
    m_stack->setVisible(!content.stack.empty());
    m_code->setVisible(content.canShow);
    m_halt->setVisible(content.canHalt);
    m_snapshot->setVisible(!content.canHalt && !content.saved.empty());
    if (!isVisible())
        QDialog::show();
}

void FaultDialog::setOld()
{
    m_note->setText(tr("The program has gone on, or was reset, since this was read."));
    m_note->show();
    m_halt->hide();
    m_snapshot->hide();
}

QString FaultDialog::text() const
{
    QString all = m_content.what + QLatin1Char('\n');
    for (const QString &s : {m_content.where, m_content.hint, m_note->text()})
        if (!s.isEmpty())
            all += s + QLatin1Char('\n');
    for (const auto *rows : {&m_content.faults, &m_content.saved, &m_content.stack}) {
        if (!rows->empty())
            all += QLatin1Char('\n');
        for (const auto &r : *rows)
            all += QStringLiteral("%1%2 %3  %4").arg(QString(r.part ? 2 : 0, QLatin1Char(' ')), r.name.leftJustified(r.part ? 14 : 16), r.value.leftJustified(10), r.meaning).trimmed().prepend(QString(r.part ? 2 : 0, QLatin1Char(' '))) + QLatin1Char('\n');
    }
    return all;
}
