// What the firmware prints through SEGGER RTT, and a line to type something for it.
#pragma once
#include "probe/rtt.h"

#include <QStringDecoder>
#include <QWidget>
#include <map>
#include <optional>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;

class TerminalPanel : public QWidget {
    Q_OBJECT
public:
    explicit TerminalPanel(QWidget *parent = nullptr);

    void setChannels(const probe::RttChannels *channels); // null: none to be had
    // With SWO, each of the firmware's stimulus ports that sends something is a channel too.
    static constexpr int kSwo = 1000; // the channel of port 0
    void setSwo(bool on);
    void appendSwo(uint32_t port, const probe::Bytes &bytes, double seconds); // kept for later if it is not shown
    void setNote(const QString &text); // empty: none
    // `text` came in `seconds` after the start of the measurement.
    void append(const probe::Bytes &bytes, double seconds);

    int channel() const; // the up-buffer to show, or -1
    void select(int channel);
    QPlainTextEdit *output() const { return m_output; }
    QLineEdit *input() const { return m_input; }
    QCheckBox *times() const { return m_times; }
    int ending() const; // which of the choices
    void setEnding(int index);
    QLabel *note() const { return m_note; }
    void clear();

signals:
    void entered(const QByteArray &data);
    void channelChanged();

private:
    void insert(const QString &text);

    QComboBox *m_channel, *m_ending;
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
    QStringList m_typed; // earlier lines, for the arrow keys
    int m_recall = 0;

protected:
    bool eventFilter(QObject *object, QEvent *event) override;
};
