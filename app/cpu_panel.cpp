#include "app/cpu_panel.h"

#include <QFontDatabase>
#include <QLabel>
#include <QMenu>
#include <QPalette>
#include <QTreeWidget>
#include <QVBoxLayout>

QString CpuPanel::meaning(const QString &name, uint32_t v)
{
    QStringList parts;
    if (name == QLatin1String("xpsr")) {
        QString flags;
        for (int i = 0; i < 5; i++)
            flags += v >> (31 - i) & 1 ? QLatin1Char("NZCVQ"[i]) : QLatin1Char('-');
        static const char *const names[] = {"thread mode", nullptr, "NMI", "HardFault", "MemManage", "BusFault", "UsageFault", "SecureFault",
                                            nullptr, nullptr, nullptr, "SVCall", "DebugMonitor", nullptr, "PendSV", "SysTick"};
        const uint32_t e = v & 0x1FF;
        parts << flags << (e >= 16 ? tr("interrupt %1").arg(e - 16) : names[e] ? QLatin1String(names[e]) : tr("exception %1").arg(e));
        if (!(v & 1u << 24))
            parts << tr("not Thumb: it will fault");
    } else if (name == QLatin1String("control")) {
        parts << (v & 1 ? tr("unprivileged") : tr("privileged")) << (v & 2 ? tr("on psp") : tr("on msp"));
        if (v & 4)
            parts << tr("uses the FPU");
    } else if (name == QLatin1String("primask")) {
        parts << (v & 1 ? tr("interrupts off") : tr("interrupts on"));
    } else if (name == QLatin1String("faultmask")) {
        parts << (v & 1 ? tr("faults off too") : tr("faults on"));
    } else if (name == QLatin1String("basepri")) {
        parts << (v ? tr("only priorities below %1").arg(v) : tr("no limit"));
    } else if (name == QLatin1String("mstatus")) {
        parts << (v & 8 ? tr("interrupts on") : tr("interrupts off"));
    } else if (name == QLatin1String("mcause")) {
        static const char *const causes[] = {"instruction address misaligned", "instruction access fault", "illegal instruction", "breakpoint", "load address misaligned", "load access fault",
                                             "store address misaligned", "store access fault", "call from user mode", nullptr, nullptr, "call from machine mode"};
        const uint32_t cause = v & 0x7FFFFFFF;
        if (v >> 31)
            parts << (cause == 3 ? tr("software interrupt") : cause == 7 ? tr("timer interrupt") : cause == 11 ? tr("external interrupt") : tr("interrupt %1").arg(cause));
        else if (v) // after a reset it is 0, too
            parts << (cause < std::size(causes) && causes[cause] ? QLatin1String(causes[cause]) : tr("exception %1").arg(cause));
    } else if (name == QLatin1String("lr") && v >= 0xFFFFFF00) {
        parts << tr("return from an exception to %1, on %2").arg(v & 8 ? tr("thread mode") : tr("a handler"), v & 4 ? QStringLiteral("psp") : QStringLiteral("msp"));
    }
    return parts.join(QStringLiteral(", "));
}

CpuPanel::CpuPanel(GdbSession &gdb, QWidget *parent) : QWidget(parent), m_gdb(gdb)
{
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_tree = new QTreeWidget;
    m_tree->setHeaderLabels({tr("Register"), tr("Value"), tr("Meaning")});
    m_tree->setRootIsDecorated(false);
    m_tree->setUniformRowHeights(true);
    m_tree->setAlternatingRowColors(true);
    m_tree->setEditTriggers(QAbstractItemView::NoEditTriggers); // or else every column could be edited
    m_tree->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *item) {
        if (item->flags() & Qt::ItemIsEditable)
            m_tree->editItem(item, 1);
    });
    connect(m_tree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *item, int column) {
        if (m_filling || column != 1)
            return;
        const QString name = item->text(0), text = item->text(1).trimmed(), old = item->data(1, Qt::UserRole).toString();
        m_filling = true;
        item->setText(1, old); // until the core says otherwise
        m_filling = false;
        if (text != old && !text.isEmpty())
            m_gdb.setRegister(name, text);
    });
    connect(m_tree, &QWidget::customContextMenuRequested, this, [this](const QPoint &pos) {
        auto *item = m_tree->itemAt(pos);
        if (!item)
            return;
        bool ok = false;
        const uint32_t value = item->text(1).toUInt(&ok, 0);
        QMenu menu(this);
        if (item->flags() & Qt::ItemIsEditable)
            menu.addAction(tr("Change value…"), this, [this, name = item->text(0)] {
                if (auto *i = m_items.value(name))
                    m_tree->editItem(i, 1);
            });
        if (ok) {
            menu.addAction(tr("Show memory at %1").arg(item->text(1)), this, [this, value] { emit memoryRequested(value); });
            menu.addAction(tr("Show instructions at %1").arg(item->text(1)), this, [this, value] { emit codeRequested(value & ~1u); });
        }
        if (!menu.isEmpty())
            menu.exec(m_tree->viewport()->mapToGlobal(pos));
    });
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addWidget(m_note);
    layout->addWidget(m_tree);
    connect(&m_gdb, &GdbSession::framesChanged, this, &CpuPanel::refresh);
    connect(&m_gdb, &GdbSession::stateChanged, this, [this] {
        if (m_gdb.state() != GdbSession::State::Running) // a step takes only a moment
            refresh();
    });
    refresh();
}

void CpuPanel::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    refresh();
}

void CpuPanel::refresh()
{
    const bool halted = m_gdb.state() == GdbSession::State::Halted && !m_gdb.frames().empty();
    m_asked++;
    if (!halted) {
        m_note->setText(tr("Halt the core to see its registers."));
        m_note->show();
        m_filling = true;
        for (auto *item : std::as_const(m_items)) {
            item->setForeground(1, palette().brush(QPalette::Disabled, QPalette::Text));
            item->setFlags(item->flags() & ~Qt::ItemIsEditable);
        }
        m_filling = false;
        return;
    }
    const auto &frames = m_gdb.frames();
    const int frame = m_gdb.currentFrame();
    if (!m_gdb.shownTask().isEmpty())
        m_note->setText(tr("As the waiting task %1 left them").arg(m_gdb.shownTask()));
    else if (frame > 0)
        m_note->setText(tr("As they will be on return to %1. Unknown ones are those of the function it called").arg(frames[size_t(frame)].function));
    m_note->setVisible(frame > 0 || !m_gdb.shownTask().isEmpty());
    if (isVisible())
        m_gdb.registers([this, number = m_asked](const std::vector<GdbSession::Register> &all) {
            if (number == m_asked)
                fill(all);
        });
}

void CpuPanel::fill(const std::vector<GdbSession::Register> &all)
{
    m_filling = true;
    const bool own = m_gdb.currentFrame() == 0 && m_gdb.shownTask().isEmpty();
    QStringList names;
    for (const auto &r : all)
        names << r.name;
    QStringList shown;
    for (int i = 0; i < m_tree->topLevelItemCount(); i++)
        shown << m_tree->topLevelItem(i)->text(0);
    if (names != shown) {
        m_tree->clear();
        m_items.clear();
        for (const QString &n : std::as_const(names)) {
            auto *item = new QTreeWidgetItem(m_tree, {n});
            item->setFont(1, QFontDatabase::systemFont(QFontDatabase::FixedFont));
            m_items.insert(n, item);
        }
    }
    for (const auto &r : all) {
        auto *item = m_items.value(r.name);
        const bool changed = !item->text(1).isEmpty() && item->text(1) != r.value;
        QFont font = item->font(1);
        font.setBold(changed);
        item->setFont(1, font);
        item->setText(1, r.value);
        item->setData(1, Qt::UserRole, r.value);
        item->setForeground(1, QBrush());
        bool ok = false;
        const uint32_t v = r.value.toUInt(&ok, 0);
        QString text = ok ? meaning(r.name, v) : QString();
        if (text.isEmpty() && !r.symbol.isEmpty())
            text = r.symbol;
        else if (text.isEmpty() && r.value.startsWith(QLatin1String("0x")))
            text = v > 0x7FFFFFFF ? QStringLiteral("%1, %2").arg(v).arg(int32_t(v)) : QString::number(v);
        item->setText(2, text);
        item->setFlags(own ? item->flags() | Qt::ItemIsEditable : item->flags() & ~Qt::ItemIsEditable);
    }
    m_tree->resizeColumnToContents(0);
    m_filling = false;
}
