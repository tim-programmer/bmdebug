#include "app/terminal_panel.h"

#include <QCheckBox>
#include <QAbstractItemView>
#include <QComboBox>
#include <QFontDatabase>
#include <QHBoxLayout>
#include <QIntValidator>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QSignalBlocker>
#include <QTime>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

TerminalPanel::TerminalPanel(QWidget *parent) : QWidget(parent)
{
    m_note = new QLabel;
    m_note->setWordWrap(true);
    m_channel = new QComboBox;
    m_channel->setToolTip(tr("Which of the firmware's buffers, or which serial port, to show"));
    m_channel->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon); // names of ports can be long
    m_channel->setMinimumContentsLength(12);
    connect(m_channel, &QComboBox::activated, this, [this] {
        m_userChose = true;
        m_byItself = false;
        tick();
    });
    connect(m_channel, &QComboBox::currentIndexChanged, this, [this] {
        channelIsNew();
    });
    m_baud = new QComboBox;
    m_baud->setEditable(true);
    m_baud->setInsertPolicy(QComboBox::NoInsert);
    m_baud->setValidator(new QIntValidator(50, 20'000'000, this));
    m_baud->setToolTip(tr("Speed of the serial port, in baud. With 8 data bits, no parity and 1 stop bit"));
    for (const int b : {9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600, 1000000, 2000000})
        m_baud->addItem(QString::number(b));
    setBaud(QSettings().value(QStringLiteral("terminalBaud"), 115200).toInt());
    const auto newBaud = [this] {
        QSettings().setValue(QStringLiteral("terminalBaud"), baud());
        m_serial.reset();
        openPort();
    };
    connect(m_baud, &QComboBox::activated, this, newBaud);
    connect(m_baud->lineEdit(), &QLineEdit::editingFinished, this, [this, newBaud] {
        if (m_serial && !m_opened.espressif() && baud() != m_openedBaud)
            newBaud();
    });
    m_times = new QCheckBox(tr("Times"));
    m_times->setToolTip(tr("Start each line with when it arrived, on the plot's time line, or the time of day if nothing is measured. It can be up to 0.2 s late"));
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
        const QByteArray bytes = text.toUtf8() + m_ending->currentData().toByteArray();
        if (serial() && !(m_serial && m_serial->problem().empty() && m_serial->send({reinterpret_cast<const uint8_t *>(bytes.constData()), size_t(bytes.size())})))
            return; // it stays there, for another try
        m_input->clear();
        if (!serial())
            emit entered(bytes);
    });

    auto *bar = new QHBoxLayout;
    bar->addWidget(m_channel, 1);
    bar->addWidget(m_baud);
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
    m_timer = new QTimer(this);
    connect(m_timer, &QTimer::timeout, this, &TerminalPanel::tick);
    setChannels(nullptr);
    m_note->hide();
}

void TerminalPanel::channelIsNew()
{
    m_filter.reset();
    m_baud->setVisible(serial() && !m_ports[size_t(channel() - kSerial)].info.espressif());
    bool room = serial();
    if (m_channels && !serial())
        for (const auto &b : m_channels->down)
            room = room || b.size;
    m_input->setEnabled(room);
    note({});
    showKept();
    emit channelChanged();
}

void TerminalPanel::setSurroundings(Surroundings s)
{
    m_around = std::move(s);
    m_timer->start(50);
}

QString TerminalPanel::serialId() const { return serial() && !m_byItself ? QString::fromStdString(m_ports[size_t(channel() - kSerial)].info.id()) : QString(); }
QString TerminalPanel::serialName() const { return serial() && !m_byItself ? QString::fromStdString(m_ports[size_t(channel() - kSerial)].info.path) : QString(); }

void TerminalPanel::chooseSerial(const QString &id, const QString &name)
{
    m_byItself = false;
    m_userChose = !id.isEmpty();
    if (id.isEmpty()) {
        if (serial())
            m_channel->setCurrentIndex(0);
        fillChannels();
        return;
    }
    const auto find = [&] { return std::find_if(m_ports.begin(), m_ports.end(), [&](const Port &p) { return p.info.id() == id.toStdString(); }); };
    lookForPorts();
    auto port = find();
    if (port == m_ports.end()) {
        // All that its id() is made of, to know it when it comes.
        probe::SerialPortInfo info{.path = id.toStdString(), .description = {}, .serial = {}, .port = {}};
        if (const QStringList parts = id.split(QLatin1Char('/')); parts.size() >= 3 && parts[0].size() == 9) {
            info.path = name.toStdString();
            info.vendor = uint16_t(parts[0].left(4).toUInt(nullptr, 16));
            info.product = uint16_t(parts[0].mid(5).toUInt(nullptr, 16));
            info.interface = parts.last().toInt();
            info.serial = parts.mid(1, parts.size() - 2).join(QLatin1Char('/')).toStdString();
        }
        m_ports.push_back({std::move(info), false});
        port = m_ports.end() - 1;
    }
    m_wanted = kSerial + int(port - m_ports.begin());
    fillChannels();
}

int TerminalPanel::baud() const
{
    const int b = m_baud->currentText().toInt();
    return b >= 50 ? b : 115200;
}
void TerminalPanel::setBaud(int baud) { m_baud->setCurrentText(QString::number(baud)); }

void TerminalPanel::lookForPorts()
{
    m_looked.start();
    auto now = m_around.ports();
    const auto before = m_ports;
    for (auto &p : m_ports)
        p.present = false;
    for (auto &info : now) {
        const auto known = std::find_if(m_ports.begin(), m_ports.end(), [&](const Port &p) { return p.info.id() == info.id(); });
        if (known == m_ports.end())
            m_ports.push_back({std::move(info), true});
        else
            *known = {std::move(info), true};
    }
    const auto same = [](const Port &a, const Port &b) { return a.present == b.present && a.info.path == b.info.path && a.info.description == b.info.description; };
    if (!std::equal(before.begin(), before.end(), m_ports.begin(), m_ports.end(), same) && !m_channel->view()->isVisible())
        fillChannels();
}

void TerminalPanel::openPort()
{
    if (!serial() || !m_around.shown())
        return m_serial.reset();
    const Port &port = m_ports[size_t(channel() - kSerial)];
    if (m_serial && (!port.present || m_opened.path != port.info.path || m_opened.id() != port.info.id()))
        m_serial.reset();
    if (!port.present)
        return note(tr("%1 is not plugged in.").arg(QString::fromStdString(port.info.path)));
    if (m_serial)
        return;
    m_opened = port.info;
    m_openedBaud = baud();
    m_serial = std::make_unique<probe::SerialPort>(m_opened, uint32_t(m_openedBaud));
}

void TerminalPanel::tick()
{
    if (!m_around.shown || !m_around.shown()) {
        m_serial.reset();
        return;
    }
    const bool look = !m_looked.isValid() || m_looked.elapsed() > 1000;
    if (look)
        lookForPorts();
    // An ESP32 prints to the serial port that it has next to its JTAG, unless the program uses RTT.
    const auto espressif = m_around.espressif();
    if (espressif && !m_userChose && channel() < 0) {
        std::vector<size_t> own;
        for (size_t i = 0; i < m_ports.size(); i++)
            if (const auto &p = m_ports[i]; p.present && p.info.espressif() && (espressif->empty() || *espressif == p.info.serial || *espressif == p.info.port))
                own.push_back(i);
        if (own.size() == 1) {
            m_byItself = true;
            select(kSerial + int(own[0]));
        }
    } else if (!espressif && m_byItself) {
        m_byItself = false;
        m_channel->setCurrentIndex(0);
        fillChannels();
    }
    if (m_serial && serial()) {
        const auto bytes = m_serial->take();
        const std::string problem = m_serial->problem();
        if (!bytes.empty())
            append(bytes, m_around.now());
        if (!problem.empty()) {
            note(QString::fromStdString(problem) + QLatin1Char('.'));
            if (look)
                m_serial.reset(); // and another try
        } else if (m_serial->isOpen()) {
            note({});
        }
    }
    openPort();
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
        const bool other = m_channel->count();
        bool ports = false;
        for (size_t i = 0; i < m_ports.size(); i++) {
            const int its = kSerial + int(i);
            const auto &[info, present] = m_ports[i];
            if (!present && its != before && its != m_wanted)
                continue;
            if (!std::exchange(ports, true) && !other)
                m_channel->addItem(tr("Nothing"), -1); // opening a port can disturb whoever is at its other end
            const QString name = QString::fromStdString(info.path).section(QLatin1Char('/'), -1), what = QString::fromStdString(info.description);
            m_channel->addItem(what.isEmpty() ? name : QStringLiteral("%1: %2").arg(name, what), its);
            m_channel->setItemData(m_channel->count() - 1, what.isEmpty() ? name : what, Qt::ToolTipRole);
        }
        const int wanted = std::exchange(m_wanted, -1);
        m_channel->setCurrentIndex(std::max(0, m_channel->findData(wanted >= 0 ? wanted : before >= 0 ? before : -2)));
    }
    m_channel->setEnabled(m_channel->count() > 1);
    if (channel() != before)
        channelIsNew();
    else if (!serial()) {
        bool room = false;
        if (channels)
            for (const auto &b : channels->down)
                room = room || b.size;
        m_input->setEnabled(room);
    }
}

void TerminalPanel::setNote(const QString &text)
{
    if (!serial())
        note(text);
}

void TerminalPanel::note(const QString &text)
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

void TerminalPanel::append(const probe::Bytes &bytes, std::optional<double> seconds)
{
    const auto part = m_filter.feed(bytes);
    if (part.cleared)
        clear();
    const QString text = m_decoder(QByteArrayView(part.text));
    if (text.isEmpty())
        return;
    QString out;
    const QString time = !m_times->isChecked() ? QString()
                       : seconds ? QStringLiteral("%1  ").arg(*seconds, 9, 'f', 1) : QTime::currentTime().toString(QStringLiteral("HH:mm:ss.zzz")).chopped(2) + QStringLiteral("  ");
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
