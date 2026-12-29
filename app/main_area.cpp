#include "app/main_area.h"

#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSplitter>
#include <QTabBar>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

MainArea::MainArea(QWidget *plot, QWidget *source, QWidget *parent) : QWidget(parent), m_plot(plot), m_source(source)
{
    m_tabs = new QTabBar;
    m_tabs->setObjectName(QStringLiteral("mainTabs"));
    m_tabs->addTab(tr("Plot"));
    m_tabs->addTab(tr("Source"));
    m_tabs->setDocumentMode(true);
    m_tabs->setExpanding(false);
    m_side = new QToolButton;
    m_side->setObjectName(QStringLiteral("sideBySide"));
    m_side->setText(tr("Side by side"));
    m_side->setToolTip(tr("Shows the plot and the source at the same time"));
    m_side->setCheckable(true);
    m_side->setAutoRaise(true);
    m_head = new QWidget;
    auto *head = new QHBoxLayout(m_head);
    head->setContentsMargins(0, 0, 0, 0);
    head->addWidget(m_tabs, 1);
    head->addWidget(m_side);
    m_splitter = new QSplitter(Qt::Horizontal);
    m_splitter->addWidget(plot);
    m_splitter->addWidget(source);
    m_splitter->setChildrenCollapsible(false);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_head);
    layout->addWidget(m_splitter, 1);
    connect(m_tabs, &QTabBar::currentChanged, this, [this] { update(); });
    connect(m_side, &QToolButton::toggled, this, &MainArea::setSideBySide);
    update();
}

void MainArea::update()
{
    m_sizes = sizes();
    const bool both = m_sourceOn && m_sideBySide, source = m_sourceOn && m_tabs->currentIndex() == 1;
    m_head->setVisible(m_sourceOn);
    m_tabs->setVisible(!both);
    m_plot->setVisible(both || !source);
    m_source->setVisible(both || source);
    if (both)
        m_splitter->setSizes(m_sizes);
}

QList<int> MainArea::sizes() const
{
    const auto now = m_splitter->sizes();
    return !m_plot->isHidden() && !m_source->isHidden() && now[0] > 0 && now[1] > 0 ? now : m_sizes;
}

void MainArea::setSourceOn(bool on)
{
    m_sourceOn = on;
    update();
}

void MainArea::setSideBySide(bool on)
{
    m_sideBySide = on;
    m_side->setChecked(on);
    update();
}

void MainArea::showSource(bool source) { m_tabs->setCurrentIndex(source); }

bool MainArea::isSourceShown() const { return m_sourceOn && (m_sideBySide || m_tabs->currentIndex() == 1); }

QByteArray MainArea::save() const
{
    return QJsonDocument(QJsonObject{{"source", m_sourceOn}, {"front", m_tabs->currentIndex() == 1}, {"sideBySide", m_sideBySide},
                                     {"plotWidth", sizes()[0]}, {"sourceWidth", sizes()[1]}}).toJson(QJsonDocument::Compact);
}

void MainArea::restore(const QByteArray &saved)
{
    const QJsonObject o = QJsonDocument::fromJson(saved).object();
    m_sideBySide = false;
    update();
    m_sizes = {std::max(1, o["plotWidth"].toInt(1000)), std::max(1, o["sourceWidth"].toInt(1000))};
    setSideBySide(o["sideBySide"].toBool());
    m_tabs->setCurrentIndex(o["front"].toBool());
    setSourceOn(o["source"].toBool());
}
