// What the firmware prints through SEGGER RTT, SWO or a serial port, and a line to type something for it.
#pragma once
#include "probe/rtt.h"
#include "probe/serial_port.h"

#include <QElapsedTimer>
#include <QStringDecoder>
#include <QWidget>
#include <functional>
#include <map>
#include <memory>
#include <optional>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QTimer;

class TerminalPanel : public QWidget {
    Q_OBJECT
public:
    explicit TerminalPanel(QWidget *parent = nullptr);

    void setChannels(const probe::RttChannels *channels); // null: none to be had
    // With SWO, each of the firmware's stimulus ports that sends something is a channel too.
    static constexpr int kSwo = 1000; // the channel of port 0
    void setSwo(bool on);
    void appendSwo(uint32_t port, const probe::Bytes &bytes, double seconds); // kept for later if it is not shown
    void setNote(const QString &text); // empty: none. About RTT or SWO, so not shown with a serial port
    // `text` came in `seconds` after the start of the measurement. Without one, lines get the time of day.
    void append(const probe::Bytes &bytes, std::optional<double> seconds);

    // The serial ports of this computer are channels too. The panel reads the chosen one by itself.
    static constexpr int kSerial = 1 << 20; // the channel of the first one
    struct Surroundings {
        std::function<bool()> shown; // ports are only open while it is
        std::function<std::optional<double>()> now; // on the time line of the plot
        // The USB JTAG of an Espressif chip is to be debugged, with this ProbeInfo::id, or the only one if empty.
        std::function<std::optional<std::string>()> espressif;
        std::function<std::vector<probe::SerialPortInfo>()> ports = probe::SerialPort::list;
    };
    void setSurroundings(Surroundings s);
    bool serial() const { return channel() >= kSerial; }
    QString serialId() const; // what the user chose, or empty
    QString serialName() const;
    void chooseSerial(const QString &id, const QString &name); // it need not be plugged in
    int baud() const;
    void setBaud(int baud);

    int channel() const; // the up-buffer to show, or -1
    void select(int channel);
    QPlainTextEdit *output() const { return m_output; }
    QLineEdit *input() const { return m_input; }
    QCheckBox *times() const { return m_times; }
    int ending() const; // which of the choices
    void setEnding(int index);
    QComboBox *channels() const { return m_channel; }
    QComboBox *speed() const { return m_baud; }
    QLabel *note() const { return m_note; }
    void clear();

signals:
    void entered(const QByteArray &data);
    void channelChanged();

private:
    void insert(const QString &text);
    void lookForPorts();
    void tick();
    void openPort();
    void note(const QString &text);
    void channelIsNew();

    QComboBox *m_channel, *m_baud, *m_ending;
    QPlainTextEdit *m_output;
    QLineEdit *m_input;
    QCheckBox *m_times;
    QLabel *m_note;
    void fillChannels();
    void showKept();
    struct Kept {
        probe::Bytes bytes;
        double seconds;
    };
    std::map<uint32_t, std::vector<Kept>> m_swo; // by port
    bool m_hasSwo = false;
    std::optional<probe::RttChannels> m_channels;
    probe::RttFilter m_filter;
    QStringDecoder m_decoder{QStringDecoder::Utf8};
    bool m_lineStart = true;

    struct Port {
        probe::SerialPortInfo info;
        bool present = true;
    };
    std::vector<Port> m_ports; // in the order they were first seen, as their channels are
    std::unique_ptr<probe::SerialPort> m_serial;
    probe::SerialPortInfo m_opened; // which that is
    int m_openedBaud = 0;
    int m_wanted = -1; // the channel to choose next
    Surroundings m_around;
    QTimer *m_timer;
    QElapsedTimer m_looked;
    bool m_byItself = false; // the port was not chosen by the user
    bool m_userChose = false;
    QStringList m_typed; // earlier lines, for the arrow keys
    int m_recall = 0;

protected:
    bool eventFilter(QObject *object, QEvent *event) override;
};
