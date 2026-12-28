#include "app/disassembly_panel.h"

#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QHeaderView>
#include <QLineEdit>
#include <QMenu>
#include <QRegularExpression>
#include <QTreeWidget>
#include <QVBoxLayout>

namespace {
enum Column { Address, Text, Opcodes };
constexpr int kAddress = Qt::UserRole;
QString hex(uint32_t address) { return QStringLiteral("0x%1").arg(address, 8, 16, QLatin1Char('0')); }
} // namespace

DisassemblyPanel::DisassemblyPanel(GdbSession &gdb, QWidget *parent) : QWidget(parent), m_gdb(gdb)
{
    m_place = new QLineEdit;
    m_place->setPlaceholderText(tr("Function or address. Follows the core when it halts"));
    m_place->setClearButtonEnabled(true);
    connect(m_place, &QLineEdit::returnPressed, this, [this] {
        const QString place = m_place->text().trimmed();
        place.isEmpty() ? follow() : open(place);
    });
    m_tree = new QTreeWidget;
    m_tree->setHeaderLabels({tr("Address"), tr("Instruction"), tr("Code")});
    m_tree->setRootIsDecorated(false);
    m_tree->setUniformRowHeights(true);
    m_tree->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    m_tree->setToolTip(tr("Double-click an instruction to set or remove a breakpoint"));
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) {
        if (const uint32_t a = item->data(0, kAddress).toUInt())
            emit breakpointToggled(a);
    });
    connect(m_tree, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        const auto *item = m_tree->itemAt(pos);
        const uint32_t address = item ? item->data(0, kAddress).toUInt() : 0;
        if (!address)
            return;
        QMenu menu(this);
        menu.addAction(tr("Set or remove a breakpoint"), this, [this, address] { emit breakpointToggled(address); });
        static const QRegularExpression target(QStringLiteral("0x([0-9a-f]+)\\s*<"));
        if (const auto m = target.match(item->text(Text)); m.hasMatch())
            menu.addAction(tr("Go to %1").arg(QStringLiteral("0x") + m.captured(1)), this, [this, to = QStringLiteral("0x") + m.captured(1)] { open(to); });
        menu.exec(m_tree->viewport()->mapToGlobal(pos));
    });
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addWidget(m_place);
    layout->addWidget(m_tree);

    connect(&m_gdb, &GdbSession::framesChanged, this, &DisassemblyPanel::follow);
    connect(&m_gdb, &GdbSession::breakpointsChanged, this, &DisassemblyPanel::mark);
    const auto forget = [this] { // another program, or another connection to it
        m_files.clear();
        m_items.clear();
        m_tree->clear();
        m_current = 0;
        m_asked++;
        follow();
    };
    connect(&m_gdb, &GdbSession::sourcesChanged, this, forget);
    connect(&m_gdb, &GdbSession::stateChanged, this, [this, forget] {
        if (m_gdb.state() == GdbSession::State::Connecting)
            forget();
    });
}

void DisassemblyPanel::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    follow();
}

void DisassemblyPanel::follow()
{
    if (!isVisible())
        return;
    const auto &frames = m_gdb.frames();
    m_current = m_gdb.state() == GdbSession::State::Halted && size_t(m_gdb.currentFrame()) < frames.size() ? frames[size_t(m_gdb.currentFrame())].address : 0;
    if (m_current && !m_items.contains(m_current))
        load(hex(m_current), false);
    else
        mark();
}

void DisassemblyPanel::open(const QString &place) { load(place, true); }

QString DisassemblyPanel::sourceLine(const QString &file, int line)
{
    auto it = m_files.find(file);
    if (it == m_files.end()) {
        QStringList lines;
        if (QFile f(file); f.open(QIODevice::ReadOnly))
            lines = QString::fromUtf8(f.readAll()).split(QLatin1Char('\n'));
        it = m_files.insert(file, lines);
    }
    return it->value(line - 1).trimmed();
}

void DisassemblyPanel::load(const QString &place, bool asked)
{
    m_gdb.disassemble(place, [this, place, asked, number = ++m_asked](const std::vector<GdbSession::CodeLine> &lines, const QString &error) {
        if (number != m_asked)
            return;
        if (lines.empty()) {
            if (asked)
                emit message(tr("No instructions for %1: %2").arg(place, error));
            return;
        }
        m_tree->clear();
        m_items.clear();
        const QBrush faint = palette().brush(QPalette::PlaceholderText);
        QString function;
        for (const auto &line : lines) {
            if (line.line) {
                const QString text = sourceLine(line.file, line.line);
                auto *item = new QTreeWidgetItem(m_tree, {QString(), QStringLiteral("%1:%2  %3").arg(QFileInfo(line.file).fileName()).arg(line.line).arg(text)});
                item->setForeground(Text, faint);
                item->setToolTip(Text, text);
                item->setFlags(Qt::ItemIsEnabled);
            }
            for (const auto &i : line.instructions) {
                if (i.function != function) {
                    function = i.function;
                    auto *item = new QTreeWidgetItem(m_tree, {QString(), function + QLatin1Char(':')});
                    item->setFlags(Qt::ItemIsEnabled);
                }
                auto *item = new QTreeWidgetItem(m_tree, {hex(i.address), QString(i.text).replace(QLatin1Char('\t'), QLatin1Char(' ')), i.opcodes});
                item->setData(0, kAddress, i.address);
                if (i.function.size())
                    item->setToolTip(Address, QStringLiteral("%1 + %2").arg(i.function).arg(i.offset));
                m_items.insert(i.address, item);
            }
        }
        const int w = m_tree->fontMetrics().horizontalAdvance(QLatin1Char('0'));
        m_tree->setColumnWidth(Address, 15 * w);
        m_tree->setColumnWidth(Text, 60 * w);
        mark();
        if (asked && !lines.empty())
            m_tree->scrollToTop();
    });
}

void DisassemblyPanel::mark()
{
    QHash<uint32_t, bool> points;
    for (const auto &b : m_gdb.breakpoints())
        for (const quint32 a : b.addresses)
            points[a & ~1u] = points.value(a & ~1u) || b.enabled;
    for (auto it = m_items.cbegin(); it != m_items.cend(); ++it) {
        const auto point = points.constFind(it.key());
        const bool here = it.key() == m_current;
        it.value()->setText(Address, (point == points.cend() ? QStringLiteral("  ") : *point ? QStringLiteral("● ") : QStringLiteral("○ ")) + hex(it.key()));
        for (int c = 0; c < 3; c++) {
            it.value()->setBackground(c, here ? palette().brush(QPalette::Highlight) : QBrush());
            it.value()->setForeground(c, here ? palette().brush(QPalette::HighlightedText) : QBrush());
        }
    }
    if (auto *item = m_items.value(m_current))
        m_tree->scrollToItem(item, m_tree->visualItemRect(item).intersects(m_tree->viewport()->rect()) ? QAbstractItemView::EnsureVisible : QAbstractItemView::PositionAtCenter);
}
