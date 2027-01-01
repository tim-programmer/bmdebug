#include "app/terminal_panel.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QVBoxLayout>
#include <algorithm>

TerminalPanel::TerminalPanel(QWidget *parent) : QWidget(parent)
{
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_channel = new QComboBox;
    m_channel->setToolTip(tr("Which of the firmware's buffers to show"));
    connect(m_channel, &QComboBox::currentIndexChanged, this, [this] {
        m_filter.reset();
        showKept();
        emit channelChanged();
    });
    m_times = new QCheckBox(tr("Times"));
    m_times->setToolTip(tr("Start each line with when it arrived, on the plot's time line. It can be up to 0.2 s late"));
    m_times->setChecked(QSettings().value(QStringLiteral("terminalTimes"), false).toBool());
    connect(m_times, &QCheckBox::toggled, this, [](bool on) { QSettings().setValue(QStringLiteral("terminalTimes"), on); });
    auto *clearButton = new QPushButton(tr("Clear"));
    connect(clearButton, &QPushButton::clicked, this, &TerminalPanel::clear);
    m_output = new QPlainTextEdit;
    m_output->setReadOnly(true);
    m_output->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_output->setMaximumBlockCount(20000);
    m_output->setUndoRedoEnabled(false);
    m_input = new QLineEdit;
    m_input->setPlaceholderText(tr("Send to the target"));
    m_input->installEventFilter(this);
    m_ending = new QComboBox;
    m_ending->addItem(tr("LF"), QByteArray("\n"));
    m_ending->addItem(tr("CR"), QByteArray("\r"));
    m_ending->addItem(tr("CR LF"), QByteArray("\r\n"));
    m_ending->addItem(tr("No line end"), QByteArray());
    m_ending->setCurrentIndex(QSettings().value(QStringLiteral("terminalEnding"), 0).toInt());
    connect(m_ending, &QComboBox::currentIndexChanged, this, [](int i) { QSettings().setValue(QStringLiteral("terminalEnding"), i); });
    connect(m_input, &QLineEdit::returnPressed, this, [this] {
        const QString text = m_input->text();
        if (!text.isEmpty() && (m_typed.isEmpty() || m_typed.last() != text))
            m_typed << text;
        m_recall = int(m_typed.size());
        m_input->clear();
        emit entered(text.toUtf8() + m_ending->currentData().toByteArray());
    });

    auto *bar = new QHBoxLayout;
    bar->addWidget(m_channel, 1);
    bar->addWidget(m_times);
    bar->addWidget(clearButton);
    auto *bottom = new QHBoxLayout;
    bottom->addWidget(m_input, 1);
    bottom->addWidget(m_ending);
    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(4, 4, 4, 4);
    layout->addLayout(bar);
    layout->addWidget(m_note);
    layout->addWidget(m_output, 1);
    layout->addLayout(bottom);
    setChannels(nullptr);
    m_note->hide();
}

void TerminalPanel::setChannels(const probe::RttChannels *channels)
{
    m_channels = channels ? std::optional(*channels) : std::nullopt;
    fillChannels();
}

void TerminalPanel::setSwo(bool on)
{
    if (on == m_hasSwo)
        return;
    m_hasSwo = on;
    m_swo.clear();
    if (on)
        m_swo[0];
    fillChannels();
}

void TerminalPanel::appendSwo(uint32_t port, const probe::Bytes &bytes, double seconds)
{
    if (!m_hasSwo)
        return;
    const bool isNew = !m_swo.contains(port);
    auto &kept = m_swo[port];
    if (isNew)
        fillChannels();
    if (channel() == kSwo + int(port))
        return append(bytes, seconds);
    constexpr size_t kMost = 5000;
    if (kept.size() >= kMost)
        kept.erase(kept.begin(), kept.begin() + kMost / 2);
    kept.push_back({bytes, seconds});
}

void TerminalPanel::showKept()
{
    if (const auto it = m_swo.find(uint32_t(channel() - kSwo)); channel() >= kSwo && it != m_swo.end())
        for (const auto &k : std::exchange(it->second, {}))
            append(k.bytes, k.seconds);
}

void TerminalPanel::fillChannels()
{
    const int before = channel();
    const auto *channels = m_channels ? &*m_channels : nullptr;
    {
        const QSignalBlocker block(m_channel);
        m_channel->clear();
        if (channels)
            for (size_t i = 0; i < channels->up.size(); i++)
                if (const auto &b = channels->up[i]; b.size)
                    m_channel->addItem(b.name.empty() ? tr("Buffer %1").arg(i) : QStringLiteral("%1: %2").arg(i).arg(QString::fromStdString(b.name)), int(i));
        for (const auto &[port, kept] : m_swo)
            m_channel->addItem(port ? tr("SWO, port %1").arg(port) : tr("SWO"), kSwo + int(port));
        m_channel->setCurrentIndex(std::max(0, m_channel->findData(before)));
    }
    m_channel->setEnabled(m_channel->count() > 1);
    bool room = false;
    if (channels)
        for (const auto &b : channels->down)
            room = room || b.size;
    m_input->setEnabled(room);
    if (channel() != before) {
        m_filter.reset();
        showKept();
        emit channelChanged();
    }
}

void TerminalPanel::setNote(const QString &text)
{
    if (m_note->text() != text)
        m_note->setText(text);
    m_note->setVisible(!text.isEmpty());
}

int TerminalPanel::channel() const { return m_channel->currentIndex() < 0 ? -1 : m_channel->currentData().toInt(); }
void TerminalPanel::select(int channel) { m_channel->setCurrentIndex(m_channel->findData(channel)); }

int TerminalPanel::ending() const { return m_ending->currentIndex(); }
void TerminalPanel::setEnding(int index) { m_ending->setCurrentIndex(std::clamp(index, 0, m_ending->count() - 1)); }

void TerminalPanel::clear()
{
    m_output->clear();
    m_lineStart = true;
}

void TerminalPanel::insert(const QString &text)
{
    // Stay at the end, unless the user has scrolled up to read something.
    auto *bar = m_output->verticalScrollBar();
    const bool end = bar->value() == bar->maximum();
    QTextCursor cursor(m_output->document());
    cursor.movePosition(QTextCursor::End);
    cursor.insertText(text);
    if (end)
        bar->setValue(bar->maximum());
}

void TerminalPanel::append(const probe::Bytes &bytes, double seconds)
{
    const auto part = m_filter.feed(bytes);
    if (part.cleared)
        clear();
    const QString text = m_decoder(QByteArrayView(part.text));
    if (text.isEmpty())
        return;
    QString out;
    const QString time = m_times->isChecked() ? QStringLiteral("%1  ").arg(seconds, 9, 'f', 1) : QString();
    for (const QChar c : text) {
        if (m_lineStart)
            out += time;
        m_lineStart = c == QLatin1Char('\n');
        out += c;
    }
    insert(out);
}

bool TerminalPanel::eventFilter(QObject *object, QEvent *event)
{
    if (object == m_input && event->type() == QEvent::KeyPress) {
        const int key = static_cast<QKeyEvent *>(event)->key();
        if (key == Qt::Key_Up || key == Qt::Key_Down) {
            m_recall = std::clamp(m_recall + (key == Qt::Key_Up ? -1 : 1), 0, int(m_typed.size()));
            m_input->setText(m_typed.value(m_recall));
            return true;
        }
    }
    return QWidget::eventFilter(object, event);
}
