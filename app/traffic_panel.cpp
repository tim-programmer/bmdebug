#include "app/traffic_panel.h"

#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QSignalBlocker>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <numeric>

TrafficPanel::TrafficPanel(QWidget *parent) : QWidget(parent)
{
    m_on.fill(true);
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_tree = new QTreeWidget;
    m_tree->setRootIsDecorated(false);
    m_tree->setHeaderLabels({tr("Read from the target"), tr("Bytes/s"), tr("Share")});
    m_tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_tree->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_tree->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_tree->header()->setStretchLastSection(false);
    const std::pair<QString, QString> texts[Uses] = {
        {tr("Plotted variables"), tr("Read with each sample. While this is off, the plot has a gap")},
        {tr("Task timeline"), tr("Which task runs, read with each sample, for the timeline and the CPU load")},
        {tr("Profile"), tr("Where the core is, read with each sample while Profile is open")},
        {tr("Stream"), tr("The stream that is chosen in the toolbar. The firmware may drop data while this is off")},
        {tr("Events"), tr("What the firmware records for SystemView, while Events is open. Off also makes the firmware stop recording")},
        {tr("Variable values"), tr("The numbers in Variables and Watch, for the rows in view")},
        {tr("Task table"), tr("The kernel's lists of tasks, while Tasks is open")},
        {tr("Peripheral registers"), tr("Those in view, while Peripherals is open")},
        {tr("Memory"), tr("What the Memory windows show, as often as each is set to")},
        {tr("Terminal"), tr("Text through RTT, while Terminal is open. Nothing is sent either while this is off")},
        {tr("SWO"), tr("What the chip sends by itself, once SWO is on in the Target menu. Looking for it makes short breaks between the samples,\n"
                       "also when there is little to fetch. The profile and the events then go without it, and no writes are recorded")},
        {tr("Script"), tr("What a script samples at the moment")},
        {tr("Status and times"), tr("The time of each sample, and whether the core was reset or is in a fault. Always on")}};
    for (int i = 0; i < Uses; i++) {
        auto *row = m_rows[size_t(i)] = new QTreeWidgetItem(m_tree, {texts[i].first});
        row->setToolTip(0, texts[i].second);
        for (const int column : {1, 2})
            row->setTextAlignment(column, Qt::AlignRight | Qt::AlignVCenter);
        if (canSwitch(Use(i)))
            row->setCheckState(0, Qt::Checked);
    }
    connect(m_tree, &QTreeWidget::itemChanged, this, [this](QTreeWidgetItem *row, int column) {
        const int use = m_tree->indexOfTopLevelItem(row);
        if (column == 0 && use >= 0 && canSwitch(Use(use)))
            setOn(Use(use), row->checkState(0) == Qt::Checked);
    });
    auto *column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->addWidget(m_note);
    column->addWidget(m_tree);
    clear();
}

void TrafficPanel::setOn(Use use, bool on)
{
    if (!canSwitch(use) || m_on[use] == on)
        return;
    m_on[use] = on;
    if (!on)
        m_last[use] = m_rates[use];
    {
        const QSignalBlocker quiet(m_tree);
        m_rows[use]->setCheckState(0, on ? Qt::Checked : Qt::Unchecked);
    }
    emit switched();
}

void TrafficPanel::show(const std::array<double, Uses> &rates, const std::array<bool, Uses> &wanted, double samples)
{
    m_rates = rates;
    const double all = std::accumulate(rates.begin(), rates.end(), 0.0);
    const QLocale locale;
    const QSignalBlocker quiet(m_tree);
    for (size_t i = 0; i < Uses; i++) {
        const QString number = locale.toString(rates[i], 'f', 0);
        m_rows[i]->setText(1, !m_on[i] ? (m_last[i] >= 1 ? tr("off, was %1").arg(locale.toString(m_last[i], 'f', 0)) : tr("off"))
                              : wanted[i] || rates[i] >= 1 ? number : tr("not in use"));
        m_rows[i]->setText(2, m_on[i] && all > 0 && rates[i] >= 1 ? tr("%1%").arg(100 * rates[i] / all, 0, 'f', 1) : QString());
        const bool faint = !m_on[i] || (!wanted[i] && rates[i] < 1);
        for (int column = 0; column < 3; column++)
            m_rows[i]->setForeground(column, palette().brush(faint ? QPalette::Disabled : QPalette::Active, QPalette::Text));
    }
    m_note->setText(tr("%1 bytes/s in all, %2 samples/s. Untick what you do not need, to leave more for the rest.")
                        .arg(locale.toString(all, 'f', 0), locale.toString(samples, 'f', 0)));
}

void TrafficPanel::clear()
{
    m_rates = {};
    const QSignalBlocker quiet(m_tree);
    for (size_t i = 0; i < Uses; i++) {
        m_rows[i]->setText(1, m_on[i] ? QString() : tr("off"));
        m_rows[i]->setText(2, {});
    }
    m_note->setText(tr("Not connected. What is unticked will not be read."));
}
