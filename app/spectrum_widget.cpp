#include "app/spectrum_widget.h"
#include "app/axes.h"
#include "app/plot_widget.h"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QVBoxLayout>
#include <QWheelEvent>

using namespace axes;

static QString hertz(double hz)
{
    return hz < 1000 ? QStringLiteral("%1 Hz").arg(hz, 0, 'g', 5) : QStringLiteral("%1 kHz").arg(hz / 1000, 0, 'g', 5);
}

class SpectrumWidget::View : public QWidget {
public:
    explicit View(SpectrumWidget *owner) : QWidget(owner), m_owner(owner)
    {
        setMouseTracking(true);
        setMinimumHeight(90);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setToolTip(tr("Scroll to zoom, drag to move, double-click to see everything"));
    }
    QSize sizeHint() const override { return {600, 220}; }

protected:
    void paintEvent(QPaintEvent *) override;

    void wheelEvent(QWheelEvent *e) override
    {
        const QRectF a = area();
        const double f = std::clamp((e->position().x() - a.left()) / a.width(), 0.0, 1.0);
        const double at = m_from + f * (m_to - m_from);
        const double span = std::clamp((m_to - m_from) * std::pow(0.8, e->angleDelta().y() / 120.0), 0.001, 1.0);
        moveTo(at - f * span, span);
        e->accept();
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (e->button() == Qt::LeftButton)
            m_dragX = e->position().x();
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        const double x = e->position().x(), span = m_to - m_from;
        if (m_dragX) {
            moveTo(m_from - (x - *m_dragX) / area().width() * span, span);
            m_dragX = x;
        }
        m_cursorX = x;
        update();
    }
    void mouseReleaseEvent(QMouseEvent *) override { m_dragX.reset(); }
    void mouseDoubleClickEvent(QMouseEvent *) override { moveTo(0, 1); }
    void leaveEvent(QEvent *) override
    {
        m_cursorX.reset();
        update();
    }

private:
    QRectF area() const
    {
        const QFontMetricsF fm(font());
        return QRectF(rect()).adjusted(fm.horizontalAdvance(QStringLiteral("-4294967295")) + 12, 8, -14,
                                       -fm.height() * 2 - 12);
    }
    void moveTo(double from, double span)
    {
        m_from = std::clamp(from, 0.0, 1 - span);
        m_to = m_from + span;
        update();
    }

    SpectrumWidget *m_owner;
    double m_from = 0, m_to = 1; // visible part, as a fraction of half the sample rate
    std::optional<double> m_cursorX, m_dragX;
};

void SpectrumWidget::View::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    const QColor base = palette().color(QPalette::Base), ink = palette().color(QPalette::Text);
    const QColor muted = mix(base, ink, 0.65), grid = mix(base, ink, 0.12);
    p.fillRect(rect(), base);
    if (!m_owner->m_spectrum) {
        p.setPen(muted);
        p.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap,
                   lanesOf(m_owner->m_histories).empty() ? tr("Tick a variable to see its spectrum.")
                                                          : tr("Not enough continuous samples yet."));
        return;
    }
    const Spectrum &s = *m_owner->m_spectrum;
    const QRectF a = area();
    const QFontMetricsF fm(font());
    const bool db = m_owner->decibels();
    const double nyquist = s.sampleHz / 2, f0 = m_from * nyquist, f1 = m_to * nyquist;
    const auto toX = [&](double hz) { return a.left() + (hz - f0) / (f1 - f0) * a.width(); };

    // The vertical scale covers the whole spectrum, so it stays put while zooming.
    const double top = *std::max_element(s.amplitude.begin(), s.amplitude.end());
    double lo = 0, hi = top > 0 ? top * 1.08 : 1;
    if (db) {
        hi = top > 0 ? std::ceil(20 * std::log10(top) / 10 + 0.3) * 10 : 0;
        lo = hi - 100;
    }
    const auto toY = [&](double v) {
        if (db)
            v = v > 0 ? std::max(20 * std::log10(v), lo) : lo;
        return a.bottom() - (v - lo) / (hi - lo) * a.height();
    };

    const double xStep = tickStep(f1 - f0, a.width() / 110);
    for (double k = std::ceil(f0 / xStep); k * xStep <= f1; k++) {
        const double x = toX(k * xStep);
        p.setPen(QPen(grid, 1));
        p.drawLine(QPointF(x, a.top()), QPointF(x, a.bottom()));
        p.setPen(muted);
        p.drawText(QRectF(x - 60, a.bottom() + 4, 120, fm.height()), Qt::AlignCenter, tickLabel(k * xStep, xStep));
    }
    const double yStep = tickStep(hi - lo, std::clamp(a.height() / (fm.height() * 2), 1.0, 6.0));
    for (double k = std::ceil(lo / yStep); k * yStep <= hi; k++) {
        const double y = a.bottom() - (k * yStep - lo) / (hi - lo) * a.height();
        p.setPen(QPen(grid, 1));
        p.drawLine(QPointF(a.left(), y), QPointF(a.right(), y));
        p.setPen(muted);
        p.drawText(QRectF(0, y - fm.height() / 2, a.left() - 6, fm.height()), Qt::AlignRight | Qt::AlignVCenter,
                   tickLabel(k * yStep, yStep));
    }
    p.setPen(muted);
    p.drawText(QRectF(a.left(), a.bottom() + 6 + fm.height(), a.width(), fm.height()), Qt::AlignCenter,
               db ? tr("frequency (Hz); 0 dB is an amplitude of 1") : tr("frequency (Hz); peak amplitude"));

    // The highest bin in each pixel column, so narrow peaks are never lost.
    const size_t bins = s.amplitude.size();
    const size_t from = size_t(std::max(0.0, std::floor(f0 / s.binHz)));
    const size_t to = std::min(bins, size_t(std::ceil(f1 / s.binHz)) + 1);
    const int slot = m_owner->m_variable->currentIndex();
    const QColor line = PlotWidget::color(slot >= 0 && size_t(slot) < m_owner->m_slots.size()
                                              ? m_owner->m_slots[size_t(slot)] : 0, palette());
    QPolygonF points;
    for (size_t i = from; i < to;) {
        const double column = std::floor(toX(double(i) * s.binHz));
        size_t best = i;
        for (i++; i < to && toX(double(i) * s.binHz) < column + 1; i++)
            if (s.amplitude[i] > s.amplitude[best])
                best = i;
        points << QPointF(toX(double(best) * s.binHz), toY(s.amplitude[best]));
    }
    p.save();
    p.setClipRect(a.adjusted(0, -2, 0, 2));
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(QPen(line, 1.5, Qt::SolidLine, Qt::RoundCap, Qt::BevelJoin));
    p.drawPolyline(points);

    if (m_cursorX && !m_dragX && *m_cursorX >= a.left() && *m_cursorX <= a.right()) {
        // Snap to the strongest bin within a few pixels, so peaks are easy to read.
        const auto binAt = [&](double x) {
            const double hz = f0 + (x - a.left()) / a.width() * (f1 - f0);
            return size_t(std::clamp(std::round(hz / s.binHz), 0.0, double(bins - 1)));
        };
        const auto begin = s.amplitude.begin();
        const auto best = std::max_element(begin + long(binAt(*m_cursorX - 4)), begin + long(binAt(*m_cursorX + 4)) + 1);
        const double hz = double(best - begin) * s.binHz;
        const QPointF at(toX(hz), toY(*best));
        p.setPen(QPen(muted, 1));
        p.drawLine(QPointF(at.x(), a.top()), QPointF(at.x(), a.bottom()));
        p.setPen(QPen(base, 2));
        p.setBrush(line);
        p.drawEllipse(at, 5, 5);
        QString text = hertz(hz) + QStringLiteral("   ") + QString::number(*best, 'g', 6);
        if (*best > 0)
            text += QStringLiteral("   %1 dB").arg(20 * std::log10(*best), 0, 'f', 1);
        const double w = fm.horizontalAdvance(text) + 12;
        const double x = at.x() + 10 + w < a.right() ? at.x() + 10 : at.x() - 10 - w;
        const QRectF box(x, a.top() + 2, w, fm.height() + 6);
        p.setPen(QPen(grid, 1));
        p.setBrush(base);
        p.drawRoundedRect(box, 3, 3);
        p.setPen(ink);
        p.drawText(box, Qt::AlignCenter, text);
    }
    p.restore();
}

SpectrumWidget::SpectrumWidget(std::vector<const History *> histories, QWidget *parent)
    : QWidget(parent), m_histories(std::move(histories))
{
    m_variable = new QComboBox;
    m_variable->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_variable->setMinimumContentsLength(12);
    m_points = new QComboBox;
    for (int n = 1024; n <= 65536; n *= 2)
        m_points->addItem(tr("%L1 samples").arg(n), n);
    m_points->setToolTip(tr("More samples separate close frequencies better, but react more slowly"));
    m_scale = new QComboBox;
    m_scale->addItems({tr("Decibels"), tr("Linear")});
    m_info = new QLabel;
    m_info->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_info->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_view = new View(this);

    auto *row = new QHBoxLayout;
    row->addWidget(m_variable);
    row->addWidget(m_points);
    row->addWidget(m_scale);
    row->addSpacing(8);
    row->addWidget(m_info, 1);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addLayout(row);
    layout->addWidget(m_view, 1);

    setPoints(8192);
    connect(m_variable, &QComboBox::currentIndexChanged, this, [this] { refresh(m_end, true); });
    connect(m_points, &QComboBox::currentIndexChanged, this, [this] { refresh(m_end, true); });
    connect(m_scale, &QComboBox::currentIndexChanged, m_view, qOverload<>(&QWidget::update));
}

void SpectrumWidget::setColors(const std::vector<int> &slots_)
{
    m_slots = slots_;
    const QString current = m_variable->currentText();
    {
        const QSignalBlocker block(m_variable);
        m_variable->clear();
        for (const Lane &lane : lanesOf(m_histories))
            m_variable->addItem(QString::fromStdString(lane.variable().name));
        m_variable->setCurrentIndex(m_variable->count() ? std::max(0, m_variable->findText(current)) : -1);
    }
    refresh(m_end, true);
}

void SpectrumWidget::refresh(double end, bool force)
{
    m_end = end;
    if (!isVisible() || (!force && m_last.isValid() && m_last.elapsed() < 100))
        return;
    m_last.start();
    const int variable = m_variable->currentIndex();
    m_spectrum.reset();
    const auto lanes = lanesOf(m_histories);
    if (variable >= 0 && size_t(variable) < lanes.size() && !lanes[size_t(variable)].history->empty()) {
        const History &h = *lanes[size_t(variable)].history;
        uint64_t last = h.find(end);
        if (last < h.end() && h.time(last) <= end)
            last++;
        m_spectrum = computeSpectrum(h, lanes[size_t(variable)].column, last, size_t(points()));
    }
    QString info;
    if (m_spectrum) {
        const auto &s = *m_spectrum;
        if (s.peakAmplitude > 0)
            info = tr("Peak %1, amplitude %2  ·  ").arg(hertz(s.peakHz)).arg(s.peakAmplitude, 0, 'g', 6);
        info += tr("mean %1  ·  %2 per bin, %3 s").arg(s.mean, 0, 'g', 4).arg(hertz(s.binHz)).arg(s.seconds, 0, 'g', 3);
        if (s.amplitude.size() * 2 < size_t(points()))
            info += tr("  ·  only %L1 samples so far").arg(s.amplitude.size() * 2);
    }
    m_info->setText(info);
    m_info->setToolTip(info);
    m_view->update();
}

bool SpectrumWidget::select(const QString &variable)
{
    const int i = m_variable->findText(variable);
    if (i >= 0)
        m_variable->setCurrentIndex(i);
    return i >= 0;
}

int SpectrumWidget::points() const { return m_points->currentData().toInt(); }
void SpectrumWidget::setPoints(int n) { m_points->setCurrentIndex(std::max(0, m_points->findData(n))); }
bool SpectrumWidget::decibels() const { return m_scale->currentIndex() == 0; }
void SpectrumWidget::setDecibels(bool on) { m_scale->setCurrentIndex(on ? 0 : 1); }

void SpectrumWidget::showEvent(QShowEvent *e)
{
    QWidget::showEvent(e);
    refresh(m_end, true);
}
