#include "app/plot_widget.h"
#include "app/axes.h"

#include <QContextMenuEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>

using namespace axes;

namespace {

constexpr double kMinSpan = 0.001, kMaxSpan = 60;

QString valueLabel(double v, probe::Type type)
{
    if (std::isnan(v))
        return QStringLiteral("–");
    return type == probe::Type::F32 ? QString::number(v, 'g', 6) : QString::number(v, 'f', 0);
}

} // namespace

QColor PlotWidget::color(int slot, const QPalette &palette)
{
    static const QRgb light[kColors] = {0xff257de0, 0xfff47230, 0xff00b894, 0xfff2a600,
                                        0xffee7fac, 0xff008a17, 0xff6a4ce2, 0xffec4647};
    static const QRgb dark[kColors] = {0xff338ced, 0xffe76624, 0xff00a888, 0xffd28e05,
                                       0xffe24d8b, 0xff0aac23, 0xff9887ef, 0xffeb6263};
    return (palette.color(QPalette::Base).lightnessF() < 0.5f ? dark : light)[slot % kColors];
}

PlotWidget::PlotWidget(const History &history, QWidget *parent) : QWidget(parent), m_history(history)
{
    setMouseTracking(true);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
}

void PlotWidget::setColors(std::vector<int> slots_)
{
    m_colors = std::move(slots_);
    update();
}

void PlotWidget::setSpan(double seconds)
{
    seconds = std::clamp(seconds, kMinSpan, kMaxSpan);
    if (seconds == m_span)
        return;
    m_span = seconds;
    update();
    emit spanChanged(m_span);
}

void PlotWidget::setPaused(bool pause)
{
    if (pause == paused())
        return;
    if (pause)
        m_viewEnd = viewEnd();
    else
        m_viewEnd.reset();
    update();
    emit viewMoved();
    emit pausedChanged(pause);
}

double PlotWidget::viewEnd() const
{
    return m_viewEnd ? *m_viewEnd : m_history.empty() ? 0 : m_history.time(m_history.end() - 1);
}

void PlotWidget::moveView(double end)
{
    if (m_history.empty())
        return;
    const double first = m_history.time(m_history.begin()), last = m_history.time(m_history.end() - 1);
    m_viewEnd = std::clamp(end, std::min(first + m_span, last), last);
    update();
    emit viewMoved();
}

QRectF PlotWidget::plotArea() const
{
    const QFontMetricsF fm(font());
    return QRectF(rect()).adjusted(fm.horizontalAdvance(QStringLiteral("-4294967295")) + 12, 6, -14,
                                   -fm.height() * 2 - 12);
}

void PlotWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const QColor base = palette().color(QPalette::Base), ink = palette().color(QPalette::Text);
    const QColor muted = mix(base, ink, 0.65), grid = mix(base, ink, 0.12);
    p.fillRect(rect(), base);

    const auto &vars = m_history.variables();
    if (vars.empty() || m_history.empty()) {
        p.setPen(muted);
        p.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap,
                   vars.empty() ? tr("Tick variables on the left to plot them.")
                                : tr("No samples yet. Press Start to connect."));
        return;
    }

    const QRectF area = plotArea();
    const QFontMetricsF fm(font());
    const double t1 = viewEnd(), t0 = t1 - m_span;
    const auto toX = [&](double t) { return area.left() + (t - t0) / m_span * area.width(); };

    // One sample either side, so lines run to the edges.
    uint64_t from = m_history.find(t0), to = m_history.find(t1);
    from = std::max(m_history.begin(), from ? from - 1 : 0);
    to = std::min(m_history.end(), to + 2);

    // The sample under the cursor, or the newest one in view.
    std::optional<uint64_t> hover;
    if (m_cursorX && *m_cursorX >= area.left() && *m_cursorX <= area.right()) {
        const double t = t0 + (*m_cursorX - area.left()) / area.width() * m_span;
        uint64_t i = m_history.find(t);
        if (i > m_history.begin() && (i == m_history.end() || t - m_history.time(i - 1) < m_history.time(i) - t))
            i--;
        if (std::abs(toX(m_history.time(i)) - *m_cursorX) < 20)
            hover = i;
    }

    const double headerH = fm.height() + 6, gap = 8;
    const double laneH = (area.height() - gap * double(vars.size() - 1)) / double(vars.size());

    // Time axis, shared by all lanes.
    const double timeStep = tickStep(m_span, area.width() / 110);
    std::vector<double> timeTicks;
    for (double k = std::ceil(t0 / timeStep); k * timeStep <= t1; k++)
        if (k >= 0)
            timeTicks.push_back(k * timeStep);
    p.setPen(muted);
    for (double t : timeTicks)
        p.drawText(QRectF(toX(t) - 60, area.bottom() + 4, 120, fm.height()), Qt::AlignCenter, tickLabel(t, timeStep));
    p.drawText(QRectF(area.left(), area.bottom() + 6 + fm.height(), area.width(), fm.height()), Qt::AlignCenter,
               tr("time since start (s)"));

    for (size_t v = 0; v < vars.size(); v++) {
        const QRectF lane(area.left(), area.top() + double(v) * (laneH + gap), area.width(), laneH);
        const QRectF plot = lane.adjusted(0, headerH, 0, 0);
        const QColor line = color(v < m_colors.size() ? m_colors[v] : int(v), palette());

        // Header: colour swatch, name, and the value at the cursor or the newest one.
        const double value = m_history.value(v, hover ? *hover : to - 1);
        const QString valueText = valueLabel(value, vars[v].type);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(line);
        p.drawRoundedRect(QRectF(lane.left(), lane.top() + fm.height() / 2 - 4, 10, 8), 2, 2);
        p.setRenderHint(QPainter::Antialiasing, false);
        const double valueW = fm.horizontalAdvance(valueText);
        p.setPen(ink);
        p.drawText(QPointF(lane.right() - valueW, lane.top() + fm.ascent()), valueText);
        p.drawText(QPointF(lane.left() + 16, lane.top() + fm.ascent()),
                   fm.elidedText(QString::fromStdString(vars[v].name), Qt::ElideMiddle, lane.width() - valueW - 30));
        if (plot.height() < 8)
            continue;

        double lo = INFINITY, hi = -INFINITY;
        for (uint64_t i = from; i < to; i++) {
            const double y = m_history.value(v, i);
            if (std::isfinite(y)) {
                lo = std::min(lo, y);
                hi = std::max(hi, y);
            }
        }
        const bool any = lo <= hi;
        if (!any)
            lo = 0, hi = 1;
        const double pad = hi > lo ? (hi - lo) * 0.06 : std::max(std::abs(hi) * 0.05, 1.0);
        lo -= pad;
        hi += pad;
        const auto toY = [&](double y) { return plot.bottom() - (y - lo) / (hi - lo) * plot.height(); };

        p.setPen(QPen(grid, 1));
        for (double t : timeTicks)
            p.drawLine(QPointF(toX(t), plot.top()), QPointF(toX(t), plot.bottom()));
        const double step = tickStep(hi - lo, std::clamp(plot.height() / (fm.height() * 2), 1.0, 6.0));
        for (double k = std::ceil(lo / step); k * step <= hi; k++) {
            const double y = toY(k * step);
            p.setPen(QPen(grid, 1));
            p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
            p.setPen(muted);
            p.drawText(QRectF(0, y - fm.height() / 2, plot.left() - 6, fm.height()),
                       Qt::AlignRight | Qt::AlignVCenter, tickLabel(k * step, step));
        }
        if (!any)
            continue;

        // At most four points per pixel column (first, lowest, highest, last), so the
        // cost of drawing does not grow with the sample count and no peak is lost.
        p.save();
        p.setClipRect(plot);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(QPen(line, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::BevelJoin));
        p.setBrush(Qt::NoBrush);
        QPolygonF points;
        const auto flush = [&] {
            if (points.size() == 1)
                p.drawPoint(points.front());
            else if (!points.empty())
                p.drawPolyline(points);
            points.clear();
        };
        for (uint64_t i = from; i < to;) {
            const double x = toX(m_history.time(i)), column = std::floor(x);
            const double open = m_history.value(v, i);
            if (!std::isfinite(open)) {
                flush();
                i++;
                continue;
            }
            double low = open, high = open, close = open, closeX = x;
            for (i++; i < to; i++) {
                const double nextX = toX(m_history.time(i)), y = m_history.value(v, i);
                if (nextX >= column + 1 || !std::isfinite(y))
                    break;
                low = std::min(low, y);
                high = std::max(high, y);
                close = y;
                closeX = nextX;
            }
            points << QPointF(x, toY(open));
            if (low < std::min(open, close))
                points << QPointF((x + closeX) / 2, toY(low));
            if (high > std::max(open, close))
                points << QPointF((x + closeX) / 2, toY(high));
            if (closeX > x)
                points << QPointF(closeX, toY(close));
        }
        flush();
        if (hover && std::isfinite(value)) {
            p.setPen(QPen(base, 2));
            p.setBrush(line);
            p.drawEllipse(QPointF(toX(m_history.time(*hover)), toY(value)), 5, 5);
        }
        p.restore();
    }

    if (hover) {
        const double t = m_history.time(*hover), x = toX(t);
        p.setPen(QPen(muted, 1));
        p.drawLine(QPointF(x, area.top() + headerH), QPointF(x, area.bottom()));
        const QString text = QString::number(t, 'f', 6) + QStringLiteral(" s");
        const double w = fm.horizontalAdvance(text) + 10;
        const QRectF box(std::clamp(x - w / 2, area.left(), area.right() - w), area.bottom() + 2, w, fm.height() + 4);
        p.fillRect(box, base);
        p.setPen(ink);
        p.drawText(box, Qt::AlignCenter, text);
    }
}

void PlotWidget::wheelEvent(QWheelEvent *e)
{
    const double steps = e->angleDelta().y() / 120.0;
    if (steps == 0)
        return;
    const double old = m_span, wanted = std::clamp(old * std::pow(0.8, steps), kMinSpan, kMaxSpan);
    if (m_viewEnd) { // keep the time under the cursor where it is
        const QRectF area = plotArea();
        const double f = std::clamp((e->position().x() - area.left()) / area.width(), 0.0, 1.0);
        const double t = *m_viewEnd - old * (1 - f);
        setSpan(wanted);
        moveView(t + m_span * (1 - f));
    } else {
        setSpan(wanted);
    }
    e->accept();
}

void PlotWidget::mousePressEvent(QMouseEvent *e)
{
    if (e->button() == Qt::LeftButton && !m_history.empty())
        m_dragX = e->position().x();
}

void PlotWidget::mouseMoveEvent(QMouseEvent *e)
{
    const double x = e->position().x();
    if (m_dragX && (paused() || std::abs(x - *m_dragX) > 4)) {
        setPaused(true); // dragging a live plot freezes it first
        moveView(*m_viewEnd - (x - *m_dragX) / plotArea().width() * m_span);
        m_dragX = x;
    }
    m_cursorX = x;
    update();
}

void PlotWidget::mouseReleaseEvent(QMouseEvent *) { m_dragX.reset(); }

void PlotWidget::leaveEvent(QEvent *)
{
    m_cursorX.reset();
    update();
}

void PlotWidget::contextMenuEvent(QContextMenuEvent *e)
{
    const auto &vars = m_history.variables();
    const QRectF area = plotArea();
    const double lane = (e->pos().y() - area.top()) / area.height() * double(vars.size());
    if (vars.empty() || lane < 0 || lane >= double(vars.size()))
        return;
    const size_t index = size_t(lane);
    QMenu menu(this);
    const QString name = QString::fromStdString(vars[index].name).replace(QLatin1Char('&'), QStringLiteral("&&"));
    const QAction *remove = menu.addAction(tr("Stop plotting %1").arg(name));
    if (menu.exec(e->globalPos()) == remove && index < vars.size())
        emit removeRequested(index);
}
