#include "app/plot_widget.h"
#include "app/axes.h"
#include "app/task_load.h"

#include <QContextMenuEvent>
#include <QHelpEvent>
#include <QKeyEvent>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QTextDocument>
#include <QToolTip>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <unordered_map>

using namespace axes;

namespace {

constexpr double kMinSpan = 0.0001, kMaxSpan = 3600;
constexpr double kGap = 8; // between lanes
constexpr int kStatsWidth = 56, kFullWidth = 85; // in average characters

QString valueLabel(double v, probe::Type type)
{
    if (std::isnan(v))
        return QStringLiteral("–");
    return type == probe::Type::F32 || type == probe::Type::F64 ? QString::number(v, 'g', 6) : QString::number(v, 'f', 0);
}

// A bar whose shade tells how much of each column's time there was something. In a few steps, so
// that neighbours can be drawn as one. Even a little shows.
void drawShares(QPainter &p, const QRectF &bar, const std::vector<float> &share, const QColor &base, const QColor &full)
{
    constexpr int kShades = 12;
    const auto shade = [&](size_t x) { return share[x] <= 0 ? 0 : std::clamp(int(std::ceil(share[x] * kShades - 0.01f)), 1, kShades); };
    for (size_t x = 0; x < share.size();) {
        const int s = shade(x);
        const size_t start = x;
        while (x < share.size() && shade(x) == s)
            x++;
        if (s > 0)
            p.fillRect(QRectF(bar.left() + double(start), bar.top(), double(x - start), bar.height()), mix(base, full, 0.25 + 0.75 * s / kShades));
    }
}

} // namespace

QString durationText(double seconds)
{
    const auto text = [](double v, const char *unit) { return QStringLiteral("%1 %2").arg(v, 0, 'g', v >= 100 ? 4 : 3).arg(QString::fromUtf8(unit)); };
    return seconds >= 1 ? text(seconds, "s") : seconds >= 1e-3 ? text(seconds * 1e3, "ms") : text(seconds * 1e6, "µs");
}

QColor PlotWidget::color(int slot, const QPalette &palette)
{
    static const QRgb light[kColors] = {0xff257de0, 0xfff47230, 0xff00b894, 0xfff2a600,
                                        0xffee7fac, 0xff008a17, 0xff6a4ce2, 0xffec4647};
    static const QRgb dark[kColors] = {0xff338ced, 0xffe76624, 0xff00a888, 0xffd28e05,
                                       0xffe24d8b, 0xff0aac23, 0xff9887ef, 0xffeb6263};
    return (palette.color(QPalette::Base).lightnessF() < 0.5f ? dark : light)[slot % kColors];
}

PlotWidget::PlotWidget(std::vector<const History *> histories, QWidget *parent)
    : QWidget(parent), m_histories(std::move(histories))
{
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAccessibleName(tr("Signal plot"));
    setAccessibleDescription(tr("Left and Right pan through samples, + and − zoom, Home shows the start and End returns to the latest samples."));
    m_lanes = new QScrollBar(Qt::Vertical, this);
    m_lanes->setAccessibleName(tr("Visible signals"));
    m_lanes->setToolTip(tr("Scroll through signals (Shift+wheel or Up and Down)"));
    m_lanes->hide();
    connect(m_lanes, &QScrollBar::valueChanged, this, qOverload<>(&PlotWidget::update));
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
    if (m_viewEnd)
        return *m_viewEnd;
    const auto range = recorded();
    return range ? range->second : 0;
}

std::optional<std::pair<double, double>> PlotWidget::recorded() const
{
    std::optional<std::pair<double, double>> range;
    auto histories = m_histories;
    if (m_taskHistory)
        histories.push_back(m_taskHistory);
    for (const auto *h : histories) {
        if (h->empty() || h->variables().empty())
            continue;
        const double first = h->time(h->begin()), last = h->time(h->end() - 1);
        range = range ? std::pair(std::min(range->first, first), std::max(range->second, last)) : std::pair(first, last);
    }
    if (m_events && !m_events->runs().empty()) {
        const double first = m_events->runs().front().begin, last = m_events->end();
        range = range ? std::pair(std::min(range->first, first), std::max(range->second, last)) : std::pair(first, last);
    }
    return range;
}

void PlotWidget::moveView(double end)
{
    const auto range = recorded();
    if (!range)
        return;
    const auto [first, last] = *range;
    m_viewEnd = std::clamp(end, std::min(first + m_span, last), last);
    update();
    emit viewMoved();
}

QRectF PlotWidget::plotArea() const
{
    const QFontMetricsF fm(font());
    const int right = m_lanes->isHidden() ? 14 : 14 + m_lanes->width();
    return QRectF(rect()).adjusted(fm.horizontalAdvance(QStringLiteral("-4294967295")) + 12, 6, -right,
                                   -fm.height() * 2 - 12);
}

QRectF PlotWidget::laneArea() const
{
    QRectF area = plotArea();
    if (!hasTimeline())
        return area;
    const QFontMetricsF fm(font());
    const double header = fm.height() + 6, wanted = header + double(timelineRows()) * (fm.height() + 2);
    const bool lanes = !lanesOf(m_histories).empty();
    area.setHeight(area.height() - (lanes ? std::min(wanted, area.height() * 0.5) + kGap : area.height()));
    return area;
}

int PlotWidget::laneAt(double y) const
{
    const QRectF area = laneArea();
    if (!recorded() || y < area.top() || y >= area.bottom() || !m_lanes->pageStep())
        return -1;
    const double stride = (area.height() + kGap) / m_lanes->pageStep();
    const int row = int((y - area.top()) / stride);
    return y < area.top() + (row + 1) * stride - kGap ? m_lanes->value() + row : -1;
}

void PlotWidget::setTasks(std::vector<TaskRow> rows)
{
    if (rows == m_tasks)
        return;
    m_tasks = std::move(rows);
    update();
}

void PlotWidget::setEvents(const EventLog *log)
{
    m_events = log;
    update();
}

void PlotWidget::showTime(double t)
{
    setPaused(true);
    moveView(t + m_span / 2);
}

void PlotWidget::setResets(std::vector<double> times)
{
    if (times == m_resets)
        return;
    m_resets = std::move(times);
    update();
}

void PlotWidget::setMarkers(std::optional<std::pair<double, double>> times)
{
    if (times == m_markers)
        return;
    const bool changed = times.has_value() != m_markers.has_value();
    m_markers = times;
    m_dragMarker = -1;
    update();
    if (changed)
        emit markersChanged(m_markers.has_value());
}

void PlotWidget::placeMarkers()
{
    if (!recorded())
        return;
    setPaused(true);
    setMarkers(std::pair(viewEnd() - m_span * 2 / 3, viewEnd() - m_span / 3));
}

void PlotWidget::setStatistics(bool on)
{
    m_statistics = on;
    update();
}

void PlotWidget::setTrigger(std::optional<Trigger::Setup> trigger, std::optional<double> at)
{
    m_trigger = std::move(trigger);
    m_triggeredAt = at;
    update();
}

QString PlotWidget::laneNote(size_t lane, bool split) const
{
    const auto lanes = lanesOf(m_histories);
    if (lane >= lanes.size())
        return {};
    const auto [h, column] = lanes[lane];
    const auto text = [](double v) { return valueLabel(v, probe::Type::F64); };
    QStringList parts;
    double from = viewEnd() - m_span, to = viewEnd();
    if (m_markers) {
        const double a = valueAt(*h, column, m_markers->first), b = valueAt(*h, column, m_markers->second);
        parts << tr("A %1   B %2   B − A %3").arg(text(a), text(b), text(b - a));
        std::tie(from, to) = std::minmax(m_markers->first, m_markers->second);
    }
    if (m_statistics) {
        const auto s = statistics(*h, column, from, to);
        if (s.samples) {
            const auto range = tr("min %1   max %2").arg(text(s.least), text(s.most));
            const auto averages = tr("mean %1   RMS %2").arg(text(s.mean), text(s.rms));
            if (split && width() < QFontMetricsF(font()).averageCharWidth() * kStatsWidth)
                parts << range << averages;
            else
                parts << range + QStringLiteral("   ") + averages;
        } else {
            parts << tr("no samples");
        }
    }
    return parts.join(split ? QStringLiteral("\n") : QStringLiteral("   "));
}

QString PlotWidget::markerNote(bool brief) const
{
    if (!m_markers)
        return {};
    const double d = m_markers->second - m_markers->first;
    QString text;
    if (!brief)
        text = tr("A %1 s   B %2 s   ").arg(m_markers->first, 0, 'f', 6).arg(m_markers->second, 0, 'f', 6);
    text += tr("B − A %1").arg((d < 0 ? QStringLiteral("−") : QString()) + durationText(std::abs(d)));
    if (const double hz = std::abs(1 / d); std::isfinite(hz))
        text += QStringLiteral("   ") + (hz >= 1e6 ? tr("%1 MHz").arg(hz / 1e6, 0, 'g', 5) : hz >= 1e3 ? tr("%1 kHz").arg(hz / 1e3, 0, 'g', 5) : tr("%1 Hz").arg(hz, 0, 'g', 5));
    return text;
}

double PlotWidget::timeAt(double x) const
{
    const QRectF area = plotArea();
    return viewEnd() - m_span * (1 - std::clamp((x - area.left()) / area.width(), 0.0, 1.0));
}

int PlotWidget::noteRows(double available) const
{
    const QFontMetricsF fm(font());
    if ((!m_markers && !m_statistics) || available < fm.height() * 3 + 6)
        return 0;
    int rows = 1;
    if (m_markers && m_statistics && width() < fm.averageCharWidth() * kFullWidth)
        rows++;
    if (m_statistics && width() < fm.averageCharWidth() * kStatsWidth)
        rows++;
    return available >= fm.height() * (rows + 2) + 6 ? rows : 1;
}

int PlotWidget::markerNear(double x) const
{
    if (!m_markers)
        return -1;
    const QRectF area = plotArea();
    const auto away = [&](double t) { return std::abs(area.left() + (t - viewEnd() + m_span) / m_span * area.width() - x); };
    const double a = away(m_markers->first), b = away(m_markers->second);
    return std::min(a, b) > 6 ? -1 : a < b ? 0 : 1;
}

double PlotWidget::eventNear(double t) const
{
    const double most = 8 / plotArea().width() * m_span, from = t - most, to = t + most;
    double best = t, distance = most;
    const auto offer = [&](double at) {
        if (const double d = std::abs(at - t); d <= distance) {
            best = at;
            distance = d;
        }
    };
    for (const double at : m_resets)
        offer(at);
    if (m_trigger && m_triggeredAt)
        offer(*m_triggeredAt);
    for (const auto *h : m_histories) // each write to a variable. Samples are not events
        if (h->steps() && !h->empty() && !h->variables().empty()) {
            const uint64_t i = std::max(h->begin(), h->find(t));
            if (i < h->end())
                offer(h->time(i));
            if (i > h->begin())
                offer(h->time(i - 1));
        }
    if (m_events) {
        const auto &runs = m_events->runs();
        for (auto r = std::lower_bound(runs.begin(), runs.end(), from, [](const auto &x, double at) { return x.begin < at; }); r != runs.end() && r->begin <= to; r++)
            offer(r->begin);
        const auto &notes = m_events->notes();
        for (auto n = std::lower_bound(notes.begin(), notes.end(), from, [](const auto &x, double at) { return x.time < at; }); n != notes.end() && n->time <= to; n++)
            offer(n->time);
        for (const auto *spans : {&m_events->waits(), &m_events->marked()})
            for (auto s = std::lower_bound(spans->begin(), spans->end(), from, [](const auto &x, double at) { return x.end < at; }); s != spans->end(); s++) {
                if (s->begin > to && s->end > to + 60) // as in drawEvents()
                    break;
                offer(s->begin);
                offer(s->end);
            }
    } else if (m_taskHistory && !m_taskHistory->empty()) { // where another task was seen to run
        const History &h = *m_taskHistory;
        for (uint64_t i = std::max(h.begin() + 1, h.find(from)); i < h.end() && h.time(i) <= to; i++)
            for (size_t core = 0; core < h.variables().size(); core++) {
                const double before = h.value(core, i - 1), now = h.value(core, i);
                if (before != now && (std::isfinite(before) || std::isfinite(now)))
                    offer(h.time(i));
            }
    }
    return best;
}

void PlotWidget::drawMarkers(QPainter &p, const QRectF &area) const
{
    const QFontMetricsF fm(font());
    const QColor base = palette().color(QPalette::Base), ink = palette().color(QPalette::Text);
    const double t0 = viewEnd() - m_span;
    const auto toX = [&](double t) { return area.left() + (t - t0) / m_span * area.width(); };
    double free = -INFINITY;
    for (const auto &[t, name] : {std::pair(std::min(m_markers->first, m_markers->second), m_markers->first <= m_markers->second ? "A" : "B"),
                                  std::pair(std::max(m_markers->first, m_markers->second), m_markers->first <= m_markers->second ? "B" : "A")}) {
        const double x = toX(t);
        if (x < area.left() - 0.5 || x > area.right() + 0.5)
            continue;
        p.setPen(QPen(ink, 1));
        p.drawLine(QPointF(x, area.top()), QPointF(x, area.bottom()));
        const double w = fm.horizontalAdvance(QLatin1String(name)) + 8;
        const QRectF box(std::max(free, std::min(x, area.right() - w)), area.top(), w, fm.height());
        free = box.right() + 1;
        p.fillRect(box, ink);
        p.setPen(base);
        p.drawText(box, Qt::AlignCenter, QLatin1String(name));
    }
}

void PlotWidget::drawResets(QPainter &p, const QRectF &area) const
{
    const double t1 = viewEnd(), t0 = t1 - m_span;
    const QFontMetricsF fm(font());
    const QColor line = mix(palette().color(QPalette::Base), palette().color(QPalette::Text), 0.65);
    const QString text = tr("reset");
    const double w = fm.horizontalAdvance(text) + 6;
    double free = area.left(); // no text before this
    for (const double t : m_resets) {
        if (t < t0 || t > t1)
            continue;
        const double x = area.left() + (t - t0) / m_span * area.width();
        p.setPen(QPen(line, 1, Qt::DashLine));
        p.drawLine(QPointF(x, area.top()), QPointF(x, area.bottom()));
        const double left = x + w <= area.right() ? x + 3 : x - w;
        if (left < free)
            continue; // the line has to do
        free = left + w;
        const QRectF box(left, area.top() + 2, w, fm.height());
        p.fillRect(box, palette().color(QPalette::Base));
        p.setPen(line);
        p.drawText(box, Qt::AlignCenter, text);
    }
}

void PlotWidget::drawTimeline(QPainter &p, const QRectF &area, const std::vector<double> &timeTicks) const
{
    const QColor base = palette().color(QPalette::Base), ink = palette().color(QPalette::Text);
    const QColor muted = mix(base, ink, 0.65), grid = mix(base, ink, 0.12);
    const QFontMetricsF fm(font());
    const History &h = *m_taskHistory;
    const double t1 = viewEnd(), t0 = t1 - m_span, headerH = fm.height() + 6;
    const QRectF plot = area.adjusted(0, headerH, 0, 0);
    const auto toX = [&](double t) { return plot.left() + (t - t0) / m_span * plot.width(); };
    const size_t columns = size_t(std::max(1.0, std::ceil(plot.width())));

    // How much of each pixel column each task had. The last row is for tasks without one.
    const size_t other = m_tasks.size();
    std::vector<std::vector<float>> share(other + 1, std::vector<float>(columns));
    const auto rowOf = [&](double id) {
        const auto it = std::find_if(m_tasks.begin(), m_tasks.end(), [&](const TaskRow &r) { return r.id == uint32_t(id); });
        return size_t(it - m_tasks.begin());
    };
    uint64_t from = h.find(t0);
    const uint64_t to = std::min(h.end(), h.find(t1) + 1);
    from = std::max(h.begin(), from ? from - 1 : 0);
    const double longest = longestStep(h, from, to);
    const size_t cores = h.variables().size();
    for (size_t core = 0; core < cores; core++) {
        double lastId = NAN;
        size_t row = other;
        for (uint64_t i = from; i + 1 < to; i++) {
            const double id = h.value(core, i), begin = h.time(i), end = h.time(i + 1);
            if (!std::isfinite(id) || end - begin > longest)
                continue;
            if (id != lastId) {
                row = rowOf(id);
                lastId = id;
            }
            const double a = std::max(0.0, toX(begin) - plot.left()), b = std::min(double(columns), toX(end) - plot.left());
            for (size_t x = size_t(a); double(x) < b; x++)
                share[row][x] += float(std::min(b, double(x + 1)) - std::max(a, double(x)));
        }
    }
    if (cores > 1) // "others" can be on several at a time
        for (float &s : share[other])
            s = std::min(s, 1.0f);
    const bool others = std::any_of(share[other].begin(), share[other].end(), [](float s) { return s > 0; });
    const size_t rows = other + others;

    p.setPen(ink);
    p.drawText(QPointF(plot.left(), area.top() + fm.ascent()), cores > 1 ? tr("Running tasks") : tr("Running task"));
    p.setPen(QPen(grid, 1));
    for (double t : timeTicks)
        p.drawLine(QPointF(toX(t), plot.top()), QPointF(toX(t), plot.bottom()));
    if (rows == 0)
        return;
    const double rowH = std::min(plot.height() / double(rows), fm.height() + 2);
    const auto name = [&](size_t r) { return r < other ? m_tasks[r].name : tr("others"); };

    // The task of each core at the cursor, or the newest ones.
    std::vector<size_t> at;
    if (to > from) {
        uint64_t i = to - 1;
        if (m_cursorX && *m_cursorX >= plot.left() && *m_cursorX <= plot.right()) {
            i = h.find(t0 + (*m_cursorX - plot.left()) / plot.width() * m_span);
            i = std::clamp(i ? i - 1 : 0, from, to - 1); // a sample holds until the next one
        }
        for (size_t core = 0; core < cores; core++)
            if (std::isfinite(h.value(core, i)))
                at.push_back(rowOf(h.value(core, i)));
    }
    if (!at.empty()) {
        QStringList names;
        for (const size_t r : at)
            names << name(r);
        p.setPen(ink);
        p.drawText(QRectF(plot.left(), area.top(), plot.width(), fm.height()), Qt::AlignRight | Qt::AlignTop, names.join(QStringLiteral(" | ")));
    }

    const QColor accent = palette().color(QPalette::Highlight);
    for (size_t r = 0; r < rows; r++) {
        const double top = plot.top() + double(r) * rowH;
        if (rowH >= fm.height() * 0.8) {
            p.setPen(std::find(at.begin(), at.end(), r) != at.end() ? ink : muted);
            p.drawText(QRectF(4, top, plot.left() - 10, rowH), Qt::AlignRight | Qt::AlignVCenter,
                       fm.elidedText(name(r), Qt::ElideRight, plot.left() - 10));
        }
        p.setPen(QPen(grid, 1));
        p.drawLine(QPointF(plot.left(), top + rowH), QPointF(plot.right(), top + rowH));
        const QColor full = r < other && m_tasks[r].idle ? mix(base, ink, 0.35) : accent;
        drawShares(p, QRectF(plot.left(), top + 2, plot.width(), std::max(1.0, rowH - 3)), share[r], base, full);
    }
}

void PlotWidget::drawEvents(QPainter &p, const QRectF &area, const std::vector<double> &timeTicks) const
{
    using What = EventLog::What;
    using Level = EventLog::Note::Level;
    const QColor base = palette().color(QPalette::Base), ink = palette().color(QPalette::Text);
    const QColor muted = mix(base, ink, 0.65), grid = mix(base, ink, 0.12);
    const QFontMetricsF fm(font());
    const double t1 = viewEnd(), t0 = t1 - m_span, headerH = fm.height() + 6;
    const QRectF plot = area.adjusted(0, headerH, 0, 0);
    const auto toX = [&](double t) { return plot.left() + (t - t0) / m_span * plot.width(); };
    const size_t columns = size_t(std::max(1.0, std::ceil(plot.width())));

    const auto keys = m_events->rows();
    std::vector<std::vector<float>> has(keys.size(), std::vector<float>(columns)), waits = has;
    std::vector<float> unknown(columns), halted(columns);
    std::unordered_map<EventLog::Key, size_t> rowOf;
    for (size_t r = 0; r < keys.size(); r++)
        rowOf[keys[r]] = r;
    const auto add = [&](std::vector<float> &share, double begin, double end) {
        const double a = std::max(0.0, toX(begin) - plot.left()), b = std::min(double(columns), toX(end) - plot.left());
        for (size_t x = size_t(a); double(x) < b; x++)
            share[x] += float(std::min(b, double(x + 1)) - std::max(a, double(x)));
    };
    const auto &runs = m_events->runs();
    auto run = std::upper_bound(runs.begin(), runs.end(), t0, [](double t, const auto &r) { return t < r.begin; });
    if (run != runs.begin())
        run--;
    for (; run != runs.end() && run->begin < t1; run++) {
        const double end = std::next(run) != runs.end() ? std::next(run)->begin : m_events->end();
        if (const auto r = rowOf.find(run->key); r != rowOf.end())
            add(has[r->second], run->begin, end);
        else
            add(EventLog::what(run->key) == What::Paused ? halted : unknown, run->begin, end);
    }
    for (const auto *spans : {&m_events->waits(), &m_events->marked()})
        for (auto s = std::lower_bound(spans->begin(), spans->end(), t0, [](const auto &x, double t) { return x.end < t; }); s != spans->end(); s++) {
            if (s->begin > t1 && s->end > t1 + 60)
                break;
            if (const auto r = rowOf.find(s->key); r != rowOf.end())
                add((spans == &m_events->marked() ? has : waits)[r->second], s->begin, s->end);
        }

    p.setPen(QPen(grid, 1));
    for (double t : timeTicks)
        p.drawLine(QPointF(toX(t), plot.top()), QPointF(toX(t), plot.bottom()));

    // What had the core at the cursor, and for how long.
    std::optional<size_t> at;
    QString what;
    if (m_cursorX && *m_cursorX >= plot.left() && *m_cursorX <= plot.right() && !runs.empty()) {
        const double t = t0 + (*m_cursorX - plot.left()) / plot.width() * m_span;
        auto here = std::upper_bound(runs.begin(), runs.end(), t, [](double x, const auto &r) { return x < r.begin; });
        if (here != runs.begin() && t <= m_events->end()) {
            const double end = here != runs.end() ? here->begin : m_events->end();
            here--;
            what = tr("%1 for %2").arg(m_events->name(here->key), durationText(end - here->begin));
            if (const auto r = rowOf.find(here->key); r != rowOf.end())
                at = r->second;
        }
    }
    p.setPen(ink);
    p.drawText(QPointF(plot.left(), area.top() + fm.ascent()), tr("Events"));
    const double free = plot.right() - fm.horizontalAdvance(what) - 12;
    p.drawText(QRectF(plot.left(), area.top(), plot.width(), fm.height()), Qt::AlignRight | Qt::AlignTop, what);

    const double rowH = keys.empty() ? plot.height() : std::min(plot.height() / double(keys.size()), fm.height() + 2);
    const double bottom = keys.empty() ? plot.bottom() : plot.top() + rowH * double(keys.size());
    const QColor accent = palette().color(QPalette::Highlight);
    for (size_t r = 0; r < keys.size(); r++) {
        const double top = plot.top() + double(r) * rowH;
        const What kind = EventLog::what(keys[r]);
        if (rowH >= fm.height() * 0.8) {
            p.setPen(at == r ? ink : muted);
            p.drawText(QRectF(4, top, plot.left() - 10, rowH), Qt::AlignRight | Qt::AlignVCenter,
                       fm.elidedText(m_events->name(keys[r]), Qt::ElideRight, plot.left() - 10));
        }
        p.setPen(QPen(grid, 1));
        p.drawLine(QPointF(plot.left(), top + rowH), QPointF(plot.right(), top + rowH));
        const QRectF bar(plot.left(), top + 2, plot.width(), std::max(1.0, rowH - 3));
        // Waiting is a thin line at the bottom of the row.
        drawShares(p, bar.adjusted(0, bar.height() * 0.7, 0, 0), waits[r], base, mix(base, ink, 0.45));
        drawShares(p, bar, has[r], base,
                   kind == What::Interrupt ? color(1, palette()) : kind == What::Mark ? color(2, palette())
                   : kind == What::Idle || kind == What::Scheduler || kind == What::Threads ? mix(base, ink, 0.35) : accent);
    }
    const auto across = [&](const std::vector<float> &share, Qt::BrushStyle style) {
        for (size_t x = 0; x < columns; x++) {
            const size_t start = x;
            while (x < columns && share[x] > 0.5f)
                x++;
            if (x > start)
                p.fillRect(QRectF(plot.left() + double(start), plot.top(), double(x - start), bottom - plot.top()), QBrush(muted, style));
        }
    };
    across(unknown, Qt::BDiagPattern);
    across(halted, Qt::Dense6Pattern);

    // Marks and messages, with their text where there is room for it.
    const auto &notes = m_events->notes();
    double next = plot.left() + fm.horizontalAdvance(tr("Events")) + 12, last = -1;
    for (auto n = std::lower_bound(notes.begin(), notes.end(), t0, [](const auto &x, double t) { return x.time < t; }); n != notes.end() && n->time <= t1; n++) {
        const double x = toX(n->time);
        const QColor c = n->level == Level::Error || n->level == Level::Lost ? color(7, palette()) : n->level == Level::Warning ? color(3, palette()) : color(2, palette());
        if (x - last < 1 && n->level < Level::Warning)
            continue;
        last = x;
        p.setPen(QPen(c, 1));
        p.drawLine(QPointF(x, plot.top() - 3), QPointF(x, bottom));
        const QString text = fm.elidedText(n->text, Qt::ElideRight, 160);
        const double w = fm.horizontalAdvance(text);
        if (x < next || x + w > free)
            continue;
        p.setPen(muted);
        p.drawText(QPointF(x, area.top() + fm.ascent()), text);
        next = x + w + 10;
    }
}

void PlotWidget::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const QColor base = palette().color(QPalette::Base), ink = palette().color(QPalette::Text);
    const QColor muted = mix(base, ink, 0.65), grid = mix(base, ink, 0.12);
    p.fillRect(rect(), base);

    const auto lanes = lanesOf(m_histories);
    if (!recorded()) {
        m_lanes->hide();
        m_lanes->setValue(0);
        return;
    }

    const QFontMetricsF fm(font());
    // A short window, or another dock below, can leave room only for the
    // headers. Always show whole signals, including their graphs.
    const double available = laneArea().height();
    const int rows = noteRows(available);
    const double headerH = (1 + rows) * fm.height() + 6;
    const int count = std::min(int(lanes.size()), std::max(1, int((available + kGap) / (headerH + fm.height() * 1.5 + kGap))));
    m_lanes->setRange(0, int(lanes.size()) - count);
    m_lanes->setPageStep(count);
    if (m_lanes->maximum()) {
        const int w = m_lanes->sizeHint().width();
        m_lanes->setGeometry(width() - w, 6, w, qRound(available));
    }
    m_lanes->setVisible(m_lanes->maximum() > 0);
    const size_t first = size_t(m_lanes->value()), end = first + size_t(count);
    const QRectF area = plotArea(), upper = laneArea();
    const double stride = count ? (available + kGap) / count : 0;
    const double t1 = viewEnd(), t0 = t1 - m_span;
    const auto toX = [&](double t) { return area.left() + (t - t0) / m_span * area.width(); };

    // The nearest sample to the cursor in each lane, if there is one close by.
    std::vector<std::optional<uint64_t>> hover(lanes.size());
    std::optional<double> hoverTime; // of the very nearest
    if (m_cursorX && *m_cursorX >= area.left() && *m_cursorX <= area.right()) {
        const double t = t0 + (*m_cursorX - area.left()) / area.width() * m_span;
        for (size_t v = first; v < end; v++) {
            const History &h = *lanes[v].history;
            if (h.empty())
                continue;
            uint64_t i = h.find(t);
            if (i > h.begin() && (i == h.end() || t - h.time(i - 1) < h.time(i) - t))
                i--;
            if (std::abs(toX(h.time(i)) - *m_cursorX) >= 20)
                continue;
            hover[v] = i;
            if (!hoverTime || std::abs(h.time(i) - t) < std::abs(*hoverTime - t))
                hoverTime = h.time(i);
        }
    }

    // Time axis, shared by all lanes.
    const double timeStep = tickStep(m_span, area.width() / 110);
    std::vector<double> timeTicks;
    for (double k = std::ceil(t0 / timeStep); k * timeStep <= t1; k++)
        if (k >= 0)
            timeTicks.push_back(k * timeStep);
    p.setPen(muted);
    for (double t : timeTicks) {
        const QString text = tickLabel(t, timeStep);
        const double w = fm.horizontalAdvance(text);
        p.drawText(QPointF(std::min(toX(t) - w / 2, width() - w - 4), area.bottom() + 4 + fm.ascent()), text);
    }
    QString caption = m_markers ? markerNote() : tr("Time since start (s)");
    if (m_markers && fm.horizontalAdvance(caption) > width() - 12)
        caption = markerNote(true);
    QRectF label(area.left(), area.bottom() + 6 + fm.height(), area.width(), fm.height());
    if (fm.horizontalAdvance(caption) > area.width()) {
        label.setLeft(6);
        label.setRight(width() - 6);
    }
    p.drawText(label, Qt::AlignCenter, fm.elidedText(caption, Qt::ElideRight, label.width()));

    QRegion graphs; // keep marker and cursor lines off the text
    if (hasTimeline()) {
        const auto timeline = area.adjusted(0, lanes.empty() ? 0 : upper.height() + kGap, 0, 0);
        (this->*(m_events ? &PlotWidget::drawEvents : &PlotWidget::drawTimeline))(p, timeline, timeTicks);
        graphs += timeline.adjusted(0, fm.height() + 6, 0, 0).toAlignedRect();
    }

    for (size_t v = first; v < end; v++) {
        const History &h = *lanes[v].history;
        const size_t column = lanes[v].column;
        const probe::Variable &variable = lanes[v].variable();
        // One sample either side, so lines run to the edges.
        uint64_t from = h.find(t0), to = h.find(t1);
        from = std::max(h.begin(), from ? from - 1 : 0);
        to = std::min(h.end(), to + 2);

        const QRectF lane(area.left(), area.top() + double(v - first) * stride, area.width(), stride - kGap);
        const QRectF plot = lane.adjusted(0, headerH, 0, 0);
        graphs += plot.toAlignedRect();
        const QColor line = color(v < m_colors.size() ? m_colors[v] : int(v), palette());

        // Header: colour swatch, name, and the value at the cursor or the newest one.
        const double value = hover[v] ? h.value(column, *hover[v]) : to > from ? h.value(column, to - 1) : NAN;
        const QString valueText = valueLabel(value, variable.type);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(line);
        // Use the space above the scale for labels in a narrow split view.
        const double left = width() < fm.averageCharWidth() * kFullWidth ? 8 : lane.left();
        p.drawRoundedRect(QRectF(left, lane.top() + fm.height() / 2 - 4, 10, 8), 2, 2);
        p.setRenderHint(QPainter::Antialiasing, false);
        const double valueW = fm.horizontalAdvance(valueText);
        p.setPen(ink);
        p.drawText(QPointF(lane.right() - valueW, lane.top() + fm.ascent()), valueText);
        p.drawText(QPointF(left + 16, lane.top() + fm.ascent()),
                   fm.elidedText(QString::fromStdString(variable.name), Qt::ElideMiddle, lane.right() - left - valueW - 30));
        if (rows) {
            p.setPen(muted);
            double y = lane.top() + fm.ascent();
            for (const auto &note : laneNote(v, rows > 1).split(QLatin1Char('\n'))) {
                y += fm.height();
                p.drawText(QPointF(left + 16, y), fm.elidedText(note, Qt::ElideRight, lane.right() - left - 16));
            }
        }
        if (plot.height() < 8)
            continue;

        double lo = INFINITY, hi = -INFINITY;
        for (uint64_t i = from; i < to; i++) {
            const double y = h.value(column, i);
            if (std::isfinite(y)) {
                lo = std::min(lo, y);
                hi = std::max(hi, y);
            }
        }
        const bool any = lo <= hi, triggers = m_trigger && m_trigger->variable == variable;
        if (any && triggers) { // or one could not see how far off it is
            lo = std::min(lo, m_trigger->level);
            hi = std::max(hi, m_trigger->level);
        }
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
        // A signal that swings back and forth within most columns looks like a solid band. As
        // a line that is very slow to draw, so give each column a bar instead.
        constexpr double kDense = 25; // times the height of the plot
        struct Bar { double x, top, bottom; };
        std::vector<Bar> bars;
        double travel = 0;
        QPolygonF points;
        const auto flush = [&] {
            if (travel > kDense * plot.height()) {
                p.setRenderHint(QPainter::Antialiasing, false);
                for (size_t b = 0; b < bars.size(); b++) {
                    double top = bars[b].top, bottom = bars[b].bottom;
                    if (b > 0) { // leave no gap to the one before
                        top = std::min(top, bars[b - 1].bottom);
                        bottom = std::max(bottom, bars[b - 1].top);
                    }
                    p.fillRect(QRectF(bars[b].x, top - 0.75, 1, bottom - top + 1.5), line);
                }
                p.setRenderHint(QPainter::Antialiasing);
            } else if (points.size() == 1)
                p.drawPoint(points.front());
            else if (!points.empty())
                p.drawPolyline(points);
            points.clear();
            bars.clear();
            travel = 0;
        };
        for (uint64_t i = from; i < to;) {
            const double x = toX(h.time(i)), pixel = std::floor(x);
            const double open = h.value(column, i);
            if (!std::isfinite(open)) {
                flush();
                i++;
                continue;
            }
            double low = open, high = open, close = open, closeX = x;
            for (i++; i < to; i++) {
                const double nextX = toX(h.time(i)), y = h.value(column, i);
                if (nextX >= pixel + 1 || !std::isfinite(y))
                    break;
                low = std::min(low, y);
                high = std::max(high, y);
                close = y;
                closeX = nextX;
            }
            bars.push_back({pixel, toY(high), toY(low)});
            travel += bars.back().bottom - bars.back().top;
            if (h.steps() && !points.empty())
                points << QPointF(x, points.back().y());
            points << QPointF(x, toY(open));
            if (low < std::min(open, close))
                points << QPointF((x + closeX) / 2, toY(low));
            if (high > std::max(open, close))
                points << QPointF((x + closeX) / 2, toY(high));
            if (closeX > x)
                points << QPointF(closeX, toY(close));
        }
        flush();
        if (triggers) {
            const double y = toY(m_trigger->level);
            p.setRenderHint(QPainter::Antialiasing, false);
            p.setPen(QPen(ink, 1, Qt::DashLine));
            p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
            if (m_triggeredAt)
                p.drawLine(QPointF(toX(*m_triggeredAt), plot.top()), QPointF(toX(*m_triggeredAt), plot.bottom()));
            const QString text = m_trigger->edge == Trigger::Edge::Rising ? tr("trigger ↑") : m_trigger->edge == Trigger::Edge::Falling ? tr("trigger ↓") : tr("trigger ↕");
            const QRectF box(plot.left() + 4, y - fm.height() - 2 >= plot.top() ? y - fm.height() - 2 : y + 2, fm.horizontalAdvance(text) + 6, fm.height());
            p.fillRect(box, base);
            p.drawText(box, Qt::AlignCenter, text);
            p.setRenderHint(QPainter::Antialiasing);
        }
        if (hover[v] && std::isfinite(value)) {
            p.setPen(QPen(base, 2));
            p.setBrush(line);
            p.drawEllipse(QPointF(toX(h.time(*hover[v])), toY(value)), 5, 5);
        }
        p.restore();
    }

    const auto lines = area.adjusted(0, lanes.empty() ? fm.height() + 6 : headerH, 0, 0);
    p.setClipRegion(graphs);
    drawResets(p, lines);
    if (m_markers)
        drawMarkers(p, lines);

    if (hoverTime) {
        const double t = *hoverTime, x = toX(t);
        p.setPen(QPen(muted, 1));
        p.drawLine(QPointF(x, lines.top()), QPointF(x, area.bottom()));
        p.setClipping(false);
        const QString text = QString::number(t, 'f', 6) + QStringLiteral(" s");
        const double w = fm.horizontalAdvance(text) + 10;
        const QRectF box(std::clamp(x - w / 2, 0., std::max(0., width() - w)), area.bottom() + 2, w, fm.height() + 4);
        p.fillRect(box, base);
        p.setPen(ink);
        p.drawText(box, Qt::AlignCenter, text);
    }
}

bool PlotWidget::event(QEvent *e)
{
    if (e->type() != QEvent::ToolTip)
        return QWidget::event(e);
    // Keep full names and measurements available when the labels are elided.
    const auto *help = static_cast<QHelpEvent *>(e);
    const double y = help->pos().y();
    const QRectF area = laneArea();
    QString text;
    if (const int lane = laneAt(y); lane >= 0) {
        const auto lanes = lanesOf(m_histories);
        const double stride = (area.height() + kGap) / m_lanes->pageStep();
        const double header = (1 + noteRows(area.height())) * QFontMetricsF(font()).height() + 6;
        if (size_t(lane) < lanes.size() && std::fmod(y - area.top(), stride) < header)
            text = QString::fromStdString(lanes[size_t(lane)].variable().name) + QLatin1Char('\n') + laneNote(size_t(lane), true);
    } else if (y > plotArea().bottom()) {
        text = markerNote();
    }
    if (text.isEmpty())
        return QWidget::event(e);
    QToolTip::showText(help->globalPos(), Qt::convertFromPlainText(text.trimmed()), this);
    return true;
}

void PlotWidget::zoom(double steps, double anchor)
{
    const double old = m_span, wanted = std::clamp(old * std::pow(0.8, steps), kMinSpan, kMaxSpan);
    if (m_viewEnd) { // keep the time under the cursor where it is
        const double t = *m_viewEnd - old * (1 - anchor);
        setSpan(wanted);
        moveView(t + m_span * (1 - anchor));
    } else {
        setSpan(wanted);
    }
}

void PlotWidget::keyPressEvent(QKeyEvent *e)
{
    const auto range = recorded();
    if (!range || e->modifiers() & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier))
        return QWidget::keyPressEvent(e);
    switch (e->key()) {
    case Qt::Key_Plus:
    case Qt::Key_Equal: zoom(1, 0.5); break;
    case Qt::Key_Minus: zoom(-1, 0.5); break;
    case Qt::Key_Up: m_lanes->triggerAction(QAbstractSlider::SliderSingleStepSub); break;
    case Qt::Key_Down: m_lanes->triggerAction(QAbstractSlider::SliderSingleStepAdd); break;
    case Qt::Key_Home:
    case Qt::Key_Left:
    case Qt::Key_Right:
        setPaused(true);
        moveView(e->key() == Qt::Key_Home ? range->first + m_span : viewEnd() + (e->key() == Qt::Key_Left ? -0.1 : 0.1) * m_span);
        break;
    case Qt::Key_End: setPaused(false); break;
    default: return QWidget::keyPressEvent(e);
    }
}

void PlotWidget::wheelEvent(QWheelEvent *e)
{
    const auto delta = e->angleDelta();
    if ((e->modifiers() & Qt::ShiftModifier) && !m_lanes->isHidden()) {
        m_wheel += delta.y() ? delta.y() : delta.x();
        m_lanes->setValue(m_lanes->value() - m_wheel / 120);
        m_wheel %= 120;
    } else if (delta.y()) {
        const QRectF area = plotArea();
        zoom(delta.y() / 120.0, std::clamp((e->position().x() - area.left()) / area.width(), 0.0, 1.0));
    }
    e->accept();
}

void PlotWidget::mousePressEvent(QMouseEvent *e)
{
    if (e->button() != Qt::LeftButton || !recorded())
        return;
    m_dragMarker = markerNear(e->position().x());
    if (m_dragMarker < 0)
        m_dragX = e->position().x();
}

void PlotWidget::mouseMoveEvent(QMouseEvent *e)
{
    const double x = e->position().x();
    if (m_dragMarker >= 0 && m_markers)
        (m_dragMarker ? m_markers->second : m_markers->first) = e->modifiers() & Qt::ShiftModifier ? timeAt(x) : eventNear(timeAt(x));
    setCursor(m_dragMarker >= 0 || (!m_dragX && markerNear(x) >= 0) ? Qt::SplitHCursor : Qt::ArrowCursor);
    if (m_dragX && (paused() || std::abs(x - *m_dragX) > 4)) {
        setPaused(true); // dragging a live plot freezes it first
        moveView(*m_viewEnd - (x - *m_dragX) / plotArea().width() * m_span);
        m_dragX = x;
    }
    m_cursorX = x;
    update();
}

void PlotWidget::mouseReleaseEvent(QMouseEvent *)
{
    m_dragX.reset();
    m_dragMarker = -1;
}

void PlotWidget::leaveEvent(QEvent *)
{
    m_cursorX.reset();
    update();
}

void PlotWidget::contextMenuEvent(QContextMenuEvent *e)
{
    const auto lanes = lanesOf(m_histories);
    const int lane = laneAt(e->pos().y());
    const size_t index = size_t(lane);
    QMenu menu(this);
    menu.setToolTipsVisible(true);
    const QAction *remove = nullptr, *change = nullptr, *trigger = nullptr, *markA = nullptr, *markB = nullptr;
    const double time = timeAt(e->pos().x());
    if (index < lanes.size()) {
        const QString name = QString::fromStdString(lanes[index].variable().name).replace(QLatin1Char('&'), QStringLiteral("&&"));
        remove = menu.addAction(tr("Stop plotting %1").arg(name));
        trigger = menu.addAction(tr("Trigger on it…"));
        change = lanes[index].variable().computed() ? menu.addAction(tr("Change the expression…")) : nullptr;
        menu.addSeparator();
    }
    if (recorded()) {
        markA = menu.addAction(tr("Put marker A here"));
        markB = menu.addAction(tr("Put marker B here"));
    }
    menu.addActions(actions());
    if (menu.isEmpty())
        return;
    const QAction *chosen = menu.exec(e->globalPos());
    if (chosen && (chosen == markA || chosen == markB)) {
        setPaused(true);
        auto both = m_markers.value_or(std::pair(time, time));
        (chosen == markA ? both.first : both.second) = time;
        setMarkers(both);
        return;
    }
    if (!chosen || index >= lanesOf(m_histories).size())
        return;
    if (chosen == remove)
        emit removeRequested(index);
    else if (chosen == change)
        emit changeRequested(index);
    else if (chosen == trigger)
        emit triggerRequested(index);
}
