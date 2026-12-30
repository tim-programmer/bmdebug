#include "app/xy_widget.h"
#include "app/axes.h"
#include "app/plot_widget.h"

#include <QCheckBox>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QVBoxLayout>

using namespace axes;

static constexpr size_t kMostPoints = 20'000; // drawn; more would hardly look any different
static constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

class XyWidget::View : public QWidget {
public:
    explicit View(XyWidget *owner) : QWidget(owner), m_owner(owner)
    {
        setMouseTracking(true);
        setMinimumSize(120, 100);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }
    QSize sizeHint() const override { return {360, 320}; }
    void forget() { m_x = m_y = {}; } // the scales

protected:
    void paintEvent(QPaintEvent *) override;
    void mouseMoveEvent(QMouseEvent *e) override
    {
        m_cursor = e->position();
        update();
    }
    void leaveEvent(QEvent *) override
    {
        m_cursor.reset();
        update();
    }

private:
    struct Scale {
        double lo = 0, hi = 0;
        // Follows the values only when they leave it or need far less, so that it does not tremble.
        void fit(double low, double high)
        {
            const double size = high - low;
            if (low >= lo && high <= hi && size > (hi - lo) / 3)
                return;
            const double margin = size > 0 ? size * 0.08 : std::max(std::abs(low) * 0.1, 0.5);
            lo = low - margin;
            hi = high + margin;
        }
    };
    XyWidget *m_owner;
    Scale m_x, m_y;
    std::optional<QPointF> m_cursor;
};

void XyWidget::View::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const QColor base = palette().color(QPalette::Base), ink = palette().color(QPalette::Text);
    const QColor muted = mix(base, ink, 0.65), grid = mix(base, ink, 0.12);
    p.fillRect(rect(), base);
    const auto lanes = m_owner->chosen();
    const auto bounds = m_owner->bounds();
    if (!lanes || !bounds) {
        p.setPen(muted);
        p.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, lanes ? tr("No samples in view.") : tr("Plot two variables to see one against the other."));
        return;
    }
    m_x.fit(bounds->left(), bounds->right());
    m_y.fit(bounds->top(), bounds->bottom());
    const QFontMetricsF fm(font());
    const QRectF a = QRectF(rect()).adjusted(fm.horizontalAdvance(QStringLiteral("-00000.0")) + 12, 8, -14, -fm.height() * 2 - 12);
    Scale x = m_x, y = m_y;
    if (m_owner->sameScale()) { // as many units per pixel both ways
        const double unit = std::max((x.hi - x.lo) / a.width(), (y.hi - y.lo) / a.height());
        const double w = unit * a.width() / 2, h = unit * a.height() / 2, cx = (x.lo + x.hi) / 2, cy = (y.lo + y.hi) / 2;
        x = {cx - w, cx + w};
        y = {cy - h, cy + h};
    }
    const auto at = [&](const QPointF &v) {
        return QPointF(a.left() + (v.x() - x.lo) / (x.hi - x.lo) * a.width(), a.bottom() - (v.y() - y.lo) / (y.hi - y.lo) * a.height());
    };

    const double xStep = tickStep(x.hi - x.lo, std::clamp(a.width() / 90, 1.0, 10.0)), yStep = tickStep(y.hi - y.lo, std::clamp(a.height() / (fm.height() * 2), 1.0, 8.0));
    for (double k = std::ceil(x.lo / xStep); k * xStep <= x.hi; k++) {
        const double px = at({k * xStep, 0}).x();
        p.setPen(QPen(k == 0 ? mix(base, ink, 0.35) : grid, 1));
        p.drawLine(QPointF(px, a.top()), QPointF(px, a.bottom()));
        p.setPen(muted);
        p.drawText(QRectF(px - 60, a.bottom() + 4, 120, fm.height()), Qt::AlignCenter, tickLabel(k * xStep, xStep));
    }
    for (double k = std::ceil(y.lo / yStep); k * yStep <= y.hi; k++) {
        const double py = at({0, k * yStep}).y();
        p.setPen(QPen(k == 0 ? mix(base, ink, 0.35) : grid, 1));
        p.drawLine(QPointF(a.left(), py), QPointF(a.right(), py));
        p.setPen(muted);
        p.drawText(QRectF(0, py - fm.height() / 2, a.left() - 6, fm.height()), Qt::AlignRight | Qt::AlignVCenter, tickLabel(k * yStep, yStep));
    }
    p.setPen(muted);
    p.drawText(QRectF(a.left(), a.bottom() + 6 + fm.height(), a.width(), fm.height()), Qt::AlignCenter, fm.elidedText(m_owner->x(), Qt::ElideMiddle, a.width()));

    // The older, the fainter.
    p.setClipRect(a);
    const auto all = lanesOf(m_owner->m_histories);
    size_t slot = 0;
    for (size_t i = 0; i < all.size() && i < m_owner->m_slots.size(); i++)
        if (all[i].history == lanes->second.history && all[i].column == lanes->second.column)
            slot = size_t(m_owner->m_slots[i]);
    const QColor color = PlotWidget::color(int(slot), palette());
    const auto &points = m_owner->m_points;
    constexpr size_t kShades = 8;
    const bool lines = m_owner->lines();
    p.setRenderHint(QPainter::Antialiasing, lines);
    for (size_t s = 0; s < kShades; s++) {
        const size_t begin = points.size() * s / kShades, end = points.size() * (s + 1) / kShades;
        p.setPen(QPen(mix(base, color, 0.3 + 0.7 * double(s + 1) / kShades), lines ? 1.3 : 3, Qt::SolidLine, Qt::RoundCap, Qt::BevelJoin));
        QPolygonF part;
        const auto draw = [&] {
            lines && part.size() > 1 ? p.drawPolyline(part) : p.drawPoints(part);
            part.clear();
        };
        for (size_t i = begin; i < std::min(points.size(), end + (lines ? 1 : 0)); i++) // up to where the next shade starts
            if (std::isnan(points[i].x()))
                draw();
            else
                part << at(points[i]);
        draw();
    }
    for (size_t i = points.size(); i-- > 0;)
        if (!std::isnan(points[i].x())) {
            p.setRenderHint(QPainter::Antialiasing);
            p.setPen(QPen(base, 2));
            p.setBrush(color);
            p.drawEllipse(at(points[i]), 5, 5); // where it is now
            break;
        }
    if (m_cursor && a.contains(*m_cursor)) {
        const double vx = x.lo + (m_cursor->x() - a.left()) / a.width() * (x.hi - x.lo), vy = y.lo + (a.bottom() - m_cursor->y()) / a.height() * (y.hi - y.lo);
        const QString text = QStringLiteral("%1,  %2").arg(vx, 0, 'g', 5).arg(vy, 0, 'g', 5);
        const QRectF box(a.right() - fm.horizontalAdvance(text) - 14, a.top() + 2, fm.horizontalAdvance(text) + 12, fm.height() + 6);
        p.setPen(QPen(grid, 1));
        p.setBrush(base);
        p.drawRoundedRect(box, 3, 3);
        p.setPen(ink);
        p.drawText(box, Qt::AlignCenter, text);
    }
}

XyWidget::XyWidget(std::vector<const History *> histories, QWidget *parent) : QWidget(parent), m_histories(std::move(histories))
{
    m_x = new QComboBox;
    m_y = new QComboBox;
    for (auto *box : {m_x, m_y}) {
        box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        box->setMinimumContentsLength(10);
    }
    m_y->setToolTip(tr("Of the variables sampled together with the other one"));
    m_lines = new QCheckBox(tr("Lines"));
    m_lines->setToolTip(tr("Join the samples in the order of time"));
    m_same = new QCheckBox(tr("Same scale"));
    m_same->setToolTip(tr("One unit is as long both ways, so that a circle looks like one"));
    m_info = new QLabel;
    m_info->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_view = new View(this);
    auto *row = new QHBoxLayout;
    row->addWidget(m_y, 1);
    row->addWidget(new QLabel(tr("against")));
    row->addWidget(m_x, 1);
    auto *below = new QHBoxLayout;
    below->addWidget(m_lines);
    below->addWidget(m_same);
    below->addSpacing(8);
    below->addWidget(m_info, 1);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addLayout(row);
    layout->addWidget(m_view, 1);
    layout->addLayout(below);
    connect(m_x, &QComboBox::currentIndexChanged, this, [this] {
        listY();
        m_view->forget();
        again();
    });
    connect(m_y, &QComboBox::currentIndexChanged, this, [this] {
        m_view->forget();
        again();
    });
    for (auto *b : {m_lines, m_same})
        connect(b, &QCheckBox::toggled, m_view, qOverload<>(&QWidget::update));
}

QString XyWidget::x() const { return m_x->currentText(); }
QString XyWidget::y() const { return m_y->currentText(); }
bool XyWidget::lines() const { return m_lines->isChecked(); }
bool XyWidget::sameScale() const { return m_same->isChecked(); }
void XyWidget::setLines(bool on) { m_lines->setChecked(on); }
void XyWidget::setSameScale(bool on) { m_same->setChecked(on); }

void XyWidget::setColors(const std::vector<int> &slots_)
{
    m_slots = slots_;
    const QString current = x();
    {
        const QSignalBlocker block(m_x);
        m_x->clear();
        for (const Lane &lane : lanesOf(m_histories))
            m_x->addItem(QString::fromStdString(lane.variable().name));
        m_x->setCurrentIndex(m_x->count() ? std::max(0, m_x->findText(current)) : -1);
    }
    listY();
    again();
}

// Those that are sampled at the same times as the one for X.
void XyWidget::listY()
{
    const QString current = y();
    const QSignalBlocker block(m_y);
    m_y->clear();
    const auto lanes = lanesOf(m_histories);
    const auto at = size_t(m_x->currentIndex());
    if (at >= lanes.size())
        return;
    for (size_t i = 0; i < lanes.size(); i++)
        if (lanes[i].history == lanes[at].history && i != at)
            m_y->addItem(QString::fromStdString(lanes[i].variable().name), qulonglong(i));
    m_y->setCurrentIndex(m_y->count() ? std::max(0, m_y->findText(current)) : -1);
}

std::optional<std::pair<Lane, Lane>> XyWidget::chosen() const
{
    const auto lanes = lanesOf(m_histories);
    const auto a = size_t(m_x->currentIndex()), b = size_t(m_y->currentIndex() < 0 ? -1 : m_y->currentData().toInt());
    if (a >= lanes.size() || b >= lanes.size())
        return std::nullopt;
    return std::pair(lanes[a], lanes[b]);
}

bool XyWidget::select(const QString &x, const QString &y)
{
    const int a = m_x->findText(x);
    if (a < 0)
        return false;
    m_x->setCurrentIndex(a);
    const int b = m_y->findText(y);
    if (b >= 0)
        m_y->setCurrentIndex(b);
    return b >= 0;
}

void XyWidget::refresh(double from, double to, bool force)
{
    m_from = from;
    m_to = to;
    if (!isVisible() || (!force && m_last.isValid() && m_last.elapsed() < 50))
        return;
    m_last.start();
    m_points.clear();
    m_samples = 0;
    const auto lanes = chosen();
    if (lanes) {
        const History &h = *lanes->first.history;
        const uint64_t begin = h.find(from);
        uint64_t end = h.find(to);
        if (end < h.end() && h.time(end) <= to)
            end++;
        const uint64_t step = std::max<uint64_t>(1, (end - std::min(begin, end) + kMostPoints - 1) / kMostPoints);
        // One of every `step`. Not always the same one of them, as something periodic could then look like
        // a few dots. Which one depends on their number alone, or the picture would flicker as they move on.
        for (uint64_t i = begin; i < end; i++) {
            const double vx = h.value(lanes->first.column, i), vy = h.value(lanes->second.column, i);
            if (!std::isfinite(vx) || !std::isfinite(vy)) {
                if (!m_points.empty() && !std::isnan(m_points.back().x()))
                    m_points.push_back({kNaN, kNaN});
                continue;
            }
            m_samples++;
            const uint64_t block = i / step;
            if (i % step == ((block * 0x9E3779B97F4A7C15) >> 32) % step || i + 1 == end)
                m_points.push_back({vx, vy});
        }
    }
    const QString info = m_samples ? tr("%L1 samples in %2").arg(m_samples).arg(durationText(to - from)) : QString();
    m_info->setText(info);
    m_info->setToolTip(info);
    m_view->update();
}

std::optional<QRectF> XyWidget::bounds() const
{
    double x0 = INFINITY, x1 = -INFINITY, y0 = INFINITY, y1 = -INFINITY;
    for (const auto &v : m_points)
        if (!std::isnan(v.x())) {
            x0 = std::min(x0, v.x());
            x1 = std::max(x1, v.x());
            y0 = std::min(y0, v.y());
            y1 = std::max(y1, v.y());
        }
    return x0 <= x1 ? std::optional(QRectF(QPointF(x0, y0), QPointF(x1, y1))) : std::nullopt;
}

void XyWidget::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    again();
}
