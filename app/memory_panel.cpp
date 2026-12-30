#include "app/memory_panel.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QStyle>
#include <QToolButton>
#include <QScrollBar>
#include <QTime>
#include <QVBoxLayout>
#include <algorithm>
#include <bit>
#include <cmath>
#include <stdexcept>

MemoryView::MemoryView(QWidget *parent) : QAbstractScrollArea(parent)
{
    setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    setFocusPolicy(Qt::StrongFocus);
    viewport()->setCursor(Qt::IBeamCursor);
    // It would stand for all 4 GB, so a pixel would be megabytes.
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_editor = new QLineEdit(viewport());
    m_editor->setFrame(false);
    m_editor->setTextMargins(0, 0, 0, 0);
    m_editor->hide();
    m_editor->installEventFilter(this);
    updateScroll();
    goTo(m_cursor);
}

bool MemoryView::eventFilter(QObject *object, QEvent *event)
{
    if (object == m_editor && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Return || key == Qt::Key_Enter || key == Qt::Key_Escape) {
            finishEdit(key != Qt::Key_Escape);
            return true; // or it would come here as well, and start the next edit
        }
    } else if (object == m_editor && event->type() == QEvent::FocusOut) {
        finishEdit(false);
    }
    return QAbstractScrollArea::eventFilter(object, event);
}

int MemoryView::visibleRows() const { return viewport()->height() / fontMetrics().height() + 1; }
uint32_t MemoryView::top() const { return uint32_t(verticalScrollBar()->value()) * kRow; }

void MemoryView::updateScroll()
{
    const int rows = std::max(1, viewport()->height() / fontMetrics().height());
    verticalScrollBar()->setRange(0, int(0x100000000 / kRow) - rows);
    verticalScrollBar()->setPageStep(rows);
    const int cells = int(kRow / unit());
    const int width = fontMetrics().horizontalAdvance(QLatin1Char('0')) * (10 + cells * (digits() + 1) + 1 + int(kRow));
    horizontalScrollBar()->setRange(0, std::max(0, width - viewport()->width()));
    horizontalScrollBar()->setPageStep(viewport()->width());
}

void MemoryView::setFormat(Format format)
{
    finishEdit(false);
    m_format = format;
    m_cursor -= m_cursor % unit();
    updateScroll();
    viewport()->update();
}

void MemoryView::setLive(bool live)
{
    if (live == m_live)
        return;
    m_live = live;
    if (live)
        m_blocks.clear(); // something else may be readable now
    viewport()->update();
}

void MemoryView::clear()
{
    m_words.clear();
    m_blocks.clear();
    viewport()->update();
}

void MemoryView::goTo(uint32_t address)
{
    finishEdit(false);
    m_cursor = address - address % unit();
    m_blocks.clear(); // try again what could not be read
    verticalScrollBar()->setValue(int(address / kRow));
    viewport()->update();
    emit moved(m_cursor);
}

void MemoryView::moveCursor(int64_t to)
{
    if (to < 0 || to > 0xFFFFFFFF)
        return;
    finishEdit(false);
    m_cursor = uint32_t(to) - uint32_t(to) % unit();
    const int row = int(m_cursor / kRow), full = verticalScrollBar()->pageStep();
    if (row < verticalScrollBar()->value())
        verticalScrollBar()->setValue(row);
    else if (row >= verticalScrollBar()->value() + full)
        verticalScrollBar()->setValue(row - full + 1);
    viewport()->update();
    emit moved(m_cursor);
}

void MemoryView::addWords(std::vector<uint32_t> &words) const
{
    if (!isVisible())
        return;
    const uint64_t end = std::min<uint64_t>(uint64_t(top()) + uint64_t(visibleRows()) * kRow, 0x100000000);
    uint32_t tried = 1; // no block starts there
    for (uint64_t a = top(); a < end; a += 4) {
        const uint32_t address = uint32_t(a), block = address - address % kBlock;
        if (!isMemory(address))
            continue;
        const auto it = m_blocks.find(block);
        if (it == m_blocks.end() ? std::exchange(tried, block) != block : it->second)
            words.push_back(address);
    }
}

std::vector<uint32_t> MemoryView::untried() const
{
    std::vector<uint32_t> words;
    addWords(words);
    std::erase_if(words, [this](uint32_t a) { return m_blocks.contains(a - a % kBlock); });
    return words;
}

void MemoryView::showValues(const probe::Snapshot &snapshot, const std::vector<uint32_t> &changes)
{
    if (!isVisible())
        return;
    if (m_words.size() > 100'000)
        m_words.clear();
    bool update = false;
    // Whatever it has of what is in view, even if that was asked for before the view changed.
    const uint64_t end = std::min<uint64_t>(uint64_t(top()) + uint64_t(visibleRows()) * kRow, 0x100000000);
    for (uint64_t at = top(); at < end; at += 4) {
        const uint32_t a = uint32_t(at);
        uint8_t b[4];
        const auto result = snapshot.read(a, 4, b);
        if (result == probe::Snapshot::Result::Missing)
            continue;
        const uint32_t block = a - a % kBlock;
        if (result == probe::Snapshot::Result::Failed) {
            m_blocks[block] = false;
            for (uint32_t i = 0; i < kBlock; i += 4)
                m_words.erase(block + i);
            update = true;
            continue;
        }
        m_blocks.try_emplace(block, true);
        const uint32_t value = uint32_t(b[0] | b[1] << 8 | b[2] << 16) | uint32_t(b[3]) << 24;
        const auto [it, isNew] = m_words.try_emplace(a, Word{value, false});
        const bool changed = (!isNew && it->second.value != value) || std::binary_search(changes.begin(), changes.end(), a);
        update = update || isNew || changed || it->second.changed;
        it->second = {value, changed};
    }
    if (update)
        viewport()->update();
}

std::optional<uint32_t> MemoryView::valueAt(uint32_t address) const
{
    const auto it = m_words.find(address & ~3u);
    if (it == m_words.end())
        return std::nullopt;
    const uint32_t v = it->second.value >> (8 * (address & 3));
    return unit() == 1 ? v & 0xFF : unit() == 2 ? v & 0xFFFF : v;
}

QString MemoryView::textAt(uint32_t address) const
{
    const auto v = valueAt(address);
    if (!v)
        return {};
    if (m_format == Format::Float)
        return QString::number(double(std::bit_cast<float>(*v)), 'g', 7);
    return QStringLiteral("%1").arg(*v, digits(), 16, QLatin1Char('0')).toUpper();
}

QString MemoryView::charactersAt(uint32_t address) const
{
    QString text;
    for (uint32_t a = address - address % kRow, i = 0; i < kRow; i++, a++) {
        const auto it = m_words.find(a & ~3u);
        const uint32_t c = it == m_words.end() ? 0 : it->second.value >> (8 * (a & 3)) & 0xFF;
        text += it == m_words.end() ? QLatin1Char(' ') : c >= 32 && c < 127 ? QLatin1Char(char(c)) : QLatin1Char('.');
    }
    return text;
}

QRect MemoryView::cellRect(uint32_t address) const
{
    const int w = fontMetrics().horizontalAdvance(QLatin1Char('0')), h = fontMetrics().height();
    const int cell = int(address % kRow / unit());
    const int64_t row = int64_t(address / kRow) - verticalScrollBar()->value();
    return {w * (10 + cell * (digits() + 1)) - horizontalScrollBar()->value(), int(std::clamp<int64_t>(row, -2, 10000)) * h, w * digits(), h};
}

std::optional<uint32_t> MemoryView::addressAt(const QPoint &pos) const
{
    const int w = fontMetrics().horizontalAdvance(QLatin1Char('0')), h = fontMetrics().height();
    const int x = pos.x() + horizontalScrollBar()->value() - 10 * w, cell = x / (w * (digits() + 1));
    const uint64_t row = top() + uint64_t(pos.y() / h) * kRow;
    if (x < 0 || cell >= int(kRow / unit()) || row > 0xFFFFFFFF)
        return std::nullopt;
    return uint32_t(row) + uint32_t(cell) * unit();
}

void MemoryView::paintEvent(QPaintEvent *)
{
    QPainter p(viewport());
    const int w = fontMetrics().horizontalAdvance(QLatin1Char('0')), h = fontMetrics().height(), ascent = fontMetrics().ascent();
    const int left = -horizontalScrollBar()->value(), cells = int(kRow / unit());
    const QColor text = palette().color(QPalette::Text), faint = palette().color(QPalette::Disabled, QPalette::Text);
    QFont bold = font();
    bold.setBold(true);
    for (int row = 0; row < visibleRows(); row++) {
        const uint64_t at = top() + uint64_t(row) * kRow;
        if (at > 0xFFFFFFFF)
            break;
        const uint32_t address = uint32_t(at);
        const int y = row * h + ascent;
        p.setFont(font());
        p.setPen(faint);
        p.drawText(left, y, QStringLiteral("%1").arg(address, 8, 16, QLatin1Char('0')).toUpper());
        for (int c = 0; c < cells; c++) {
            const uint32_t a = address + uint32_t(c) * unit();
            const QRect box = cellRect(a);
            const bool here = a == m_cursor;
            if (here)
                p.fillRect(box.adjusted(-w / 2, 0, w / 2, 0), palette().brush(hasFocus() ? QPalette::Active : QPalette::Inactive, QPalette::Highlight));
            const QString t = textAt(a);
            const auto it = m_words.find(a & ~3u);
            const bool changed = it != m_words.end() && it->second.changed;
            p.setFont(changed ? bold : font());
            p.setPen(here ? palette().color(QPalette::HighlightedText) : t.isEmpty() || !m_live ? faint : text);
            const auto block = m_blocks.find(a - a % kBlock);
            const bool never = !isMemory(a) || (block != m_blocks.end() && !block->second);
            p.drawText(box, Qt::AlignRight | Qt::AlignVCenter, t.isEmpty() ? QString(digits(), never ? QLatin1Char('-') : QLatin1Char(' ')) : t);
        }
        p.setFont(font());
        p.setPen(m_live ? text : faint);
        const QString characters = charactersAt(address);
        for (int i = 0; i < characters.size(); i++) // one by one, in case the font is not quite monospaced
            p.drawText(left + w * (10 + cells * (digits() + 1) + 1 + i), y, characters.mid(i, 1));
    }
}

void MemoryView::resizeEvent(QResizeEvent *) { updateScroll(); }

void MemoryView::changeEvent(QEvent *event)
{
    QAbstractScrollArea::changeEvent(event);
    if (event->type() == QEvent::FontChange)
        updateScroll();
}

void MemoryView::scrollContentsBy(int, int)
{
    if (m_editor->isVisible())
        finishEdit(false);
    viewport()->update();
}

void MemoryView::mousePressEvent(QMouseEvent *event)
{
    if (const auto a = addressAt(event->pos()))
        moveCursor(*a);
}

void MemoryView::mouseDoubleClickEvent(QMouseEvent *event)
{
    if (const auto a = addressAt(event->pos())) {
        moveCursor(*a);
        edit();
    }
}

void MemoryView::keyPressEvent(QKeyEvent *event)
{
    const int64_t page = int64_t(verticalScrollBar()->pageStep()) * kRow;
    switch (event->key()) {
    case Qt::Key_Left: moveCursor(int64_t(m_cursor) - unit()); return;
    case Qt::Key_Right: moveCursor(int64_t(m_cursor) + unit()); return;
    case Qt::Key_Up: moveCursor(int64_t(m_cursor) - kRow); return;
    case Qt::Key_Down: moveCursor(int64_t(m_cursor) + kRow); return;
    case Qt::Key_PageUp: moveCursor(int64_t(m_cursor) - page); return;
    case Qt::Key_PageDown: moveCursor(int64_t(m_cursor) + page); return;
    case Qt::Key_F2:
    case Qt::Key_Return:
    case Qt::Key_Enter: edit(); return;
    default: break;
    }
    const QString t = event->text();
    const bool starts = t.size() == 1 && !(event->modifiers() & (Qt::ControlModifier | Qt::AltModifier)) &&
                        (m_format == Format::Float ? t[0].isDigit() || t[0] == u'-' || t[0] == u'.' : t[0].toLatin1() && isxdigit(uchar(t[0].toLatin1())));
    if (starts)
        edit(t);
    else
        QAbstractScrollArea::keyPressEvent(event);
}

void MemoryView::edit(const QString &text)
{
    if (!m_live || !valueAt(m_cursor)) // unread, or not there
        return;
    const int w = fontMetrics().horizontalAdvance(QLatin1Char('0'));
    m_editor->setGeometry(cellRect(m_cursor).adjusted(-w, 0, w, 0));
    m_editor->setText(text.isEmpty() ? textAt(m_cursor) : text);
    m_editor->show();
    m_editor->setFocus();
    if (text.isEmpty())
        m_editor->selectAll();
}

void MemoryView::finishEdit(bool write)
{
    if (!m_editor->isVisible())
        return;
    const QString text = m_editor->text().trimmed();
    const bool focus = m_editor->hasFocus();
    m_editor->hide();
    if (focus)
        setFocus();
    if (!write)
        return;
    bool ok = false;
    uint32_t value = 0;
    if (m_format == Format::Float) {
        const float f = text.toFloat(&ok);
        value = std::bit_cast<uint32_t>(f);
    } else {
        const qulonglong n = text.toULongLong(&ok, 16); // takes 0x as well
        ok = ok && n <= (unit() == 4 ? 0xFFFFFFFFu : (1u << 8 * unit()) - 1);
        value = uint32_t(n);
    }
    if (!ok) {
        emit message(m_format == Format::Float ? tr("%1 is not a number").arg(text)
                                               : tr("%1 is not a hexadecimal number of up to %2 digits").arg(text).arg(digits()));
        return;
    }
    probe::Edit edit;
    edit.address = m_cursor;
    for (uint32_t i = 0; i < unit(); i++) {
        edit.data.push_back(uint8_t(value >> (8 * i)));
        edit.mask.push_back(0xFF);
    }
    emit edited(edit);
    moveCursor(int64_t(m_cursor) + unit());
}

MemoryPanel::MemoryPanel(QWidget *parent) : QWidget(parent)
{
    m_view = new MemoryView;
    m_address = new QLineEdit;
    m_address->setPlaceholderText(tr("Address or variable, e.g. 0x20000000 or buffer+16"));
    m_address->setClearButtonEnabled(true);
    m_format = new QComboBox;
    m_format->addItem(tr("Bytes"));
    m_format->addItem(tr("16 bits"));
    m_format->addItem(tr("32 bits"));
    m_format->addItem(tr("Float"));
    m_note = new QLabel;
    m_note->setWordWrap(true);
    connect(m_address, &QLineEdit::returnPressed, this, [this] { open(m_address->text()); });
    connect(m_format, &QComboBox::currentIndexChanged, this, [this](int i) { m_view->setFormat(MemoryView::Format(i)); });
    connect(m_view, &MemoryView::moved, this, &MemoryPanel::updateNote);
    m_update = new QCheckBox(tr("Update"));
    m_update->setToolTip(tr("Reads what is in view over and over. Without it, that is read once, when it comes into view"));
    m_rate = new QComboBox;
    for (const int n : {1, 5, 10, 100, 1000})
        m_rate->addItem(tr("%L1 per second").arg(n), double(n));
    m_rate->addItem(tr("As fast as possible"), probe::Refresher::kMost);
    m_rate->setCurrentIndex(1);
    m_rate->setEnabled(false);
    m_rate->setToolTip(tr("How often to read it. A word is bold if it changed in any of the readings since it was last drawn, about 30 times a second"));
    auto *again = new QToolButton;
    again->setIcon(QIcon::fromTheme(QStringLiteral("view-refresh"), style()->standardIcon(QStyle::SP_BrowserReload)));
    again->setToolTip(tr("Read now"));
    m_status = new QLabel;
    m_status->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    connect(m_update, &QCheckBox::toggled, this, [this](bool on) {
        m_rate->setEnabled(on);
        m_since.invalidate();
        emit rateChanged();
    });
    connect(m_rate, &QComboBox::currentIndexChanged, this, [this] {
        m_since.invalidate();
        emit rateChanged();
    });
    connect(again, &QToolButton::clicked, this, &MemoryPanel::againRequested);
    auto *bar = new QHBoxLayout;
    bar->addWidget(m_address, 1);
    bar->addWidget(m_format);
    auto *below = new QHBoxLayout; // so that several fit next to each other
    below->addWidget(m_update);
    below->addWidget(m_rate);
    below->addWidget(again);
    below->addWidget(m_status, 1);
    m_rate->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_rate->setMinimumContentsLength(8);
    m_status->setMinimumWidth(m_status->fontMetrics().horizontalAdvance(QStringLiteral("00:00:00")) + 2);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addLayout(bar);
    layout->addWidget(m_view, 1);
    layout->addWidget(m_note);
    layout->addLayout(below);
    updateNote();
}

bool MemoryPanel::updating() const { return m_update->isChecked(); }
void MemoryPanel::setUpdating(bool on) { m_update->setChecked(on); }
double MemoryPanel::rate() const { return updating() ? m_rate->currentData().toDouble() : probe::Refresher::kOnce; }
QString MemoryPanel::status() const { return m_status->toolTip(); }

void MemoryPanel::setRate(double perSecond)
{
    if (const int i = m_rate->findData(perSecond); i >= 0)
        m_rate->setCurrentIndex(i);
}

void MemoryPanel::show(const probe::Refresher::Update &update)
{
    m_view->showValues(update.latest, update.changed);
    if (!updating()) {
        const QString now = QTime::currentTime().toString(QStringLiteral("HH:mm:ss"));
        m_status->setText(now);
        m_status->setToolTip(tr("Read at %1").arg(now));
        return;
    }
    if (!m_since.isValid()) { // that may be from before
        m_since.start();
        m_rounds = 0;
        m_status->clear();
        m_status->setToolTip({});
        return;
    }
    m_rounds += update.rounds;
    if (const double s = double(m_since.elapsed()) / 1000; s >= 1 && m_rounds > 1) {
        const double n = double(m_rounds) / s;
        m_status->setText(tr("%L1/s").arg(n, 0, 'f', n < 20 ? 1 : 0));
        m_status->setToolTip(tr("%L1 readings per second").arg(n, 0, 'f', n < 20 ? 1 : 0));
        m_rounds = 0;
        m_since.start();
    }
}

void MemoryPanel::idle()
{
    m_since.invalidate();
    if (updating())
        m_status->clear();
}

void MemoryPanel::updateNote()
{
    m_note->setText(tr("Registers are not read here, since that can change them. See Peripherals."));
    m_note->setVisible(!MemoryView::isMemory(m_view->cursor()));
}

bool MemoryPanel::open(const QString &expression)
{
    try {
        m_view->goTo(resolve(expression.trimmed()));
    } catch (const std::exception &e) {
        emit m_view->message(QString::fromUtf8(e.what()));
        return false;
    }
    m_address->setText(expression.trimmed());
    return true;
}
