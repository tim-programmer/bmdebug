// The target's memory as numbers and text, live and editable.
#pragma once
#include "probe/variables.h"
#include "probe/values.h"
#include "probe/watcher.h"

#include <QAbstractScrollArea>
#include <QElapsedTimer>
#include <QWidget>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QLineEdit;

class MemoryView : public QAbstractScrollArea {
    Q_OBJECT
public:
    enum class Format { Bytes, Half, Word, Float };
    explicit MemoryView(QWidget *parent = nullptr);

    void setFormat(Format format);
    Format format() const { return m_format; }
    void setLive(bool live);
    void clear(); // forgets what was read
    void goTo(uint32_t address);
    uint32_t cursor() const { return m_cursor; }

    // Aligned words in view. A block is first tried with one word.
    void addWords(std::vector<uint32_t> &words) const;
    void showValues(const probe::Snapshot &snapshot, const std::vector<uint32_t> &changed = {}); // the latter: also since the last time
    // Reading registers can change them or hang the chip, so memory is all that is read here.
    bool isMemory(uint32_t address) const { return probe::mayBeMemory(address, m_espressif); }
    void setEspressif(bool on) { m_espressif = on; } // its memory is elsewhere
    std::vector<uint32_t> untried() const; // what of addWords() has not been read so far

    QString textAt(uint32_t address) const; // as shown; empty if not read
    QString charactersAt(uint32_t address) const; // of the row
    QRect cellRect(uint32_t address) const;
    void edit(const QString &text = {}); // at the cursor, starting with `text` or the value

signals:
    void edited(const probe::Edit &edit);
    void message(const QString &text);
    void moved(uint32_t address); // the cursor

protected:
    bool eventFilter(QObject *object, QEvent *event) override;
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void changeEvent(QEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;
    void scrollContentsBy(int dx, int dy) override;

private:
    static constexpr uint32_t kRow = 16, kBlock = 128; // the latter as flash may only be readable in part
    struct Word {
        uint32_t value = 0;
        bool changed = false;
    };
    uint32_t unit() const { return m_format == Format::Bytes ? 1 : m_format == Format::Half ? 2 : 4; }
    int digits() const { return m_format == Format::Float ? 13 : int(2 * unit()); }
    int visibleRows() const;
    uint32_t top() const;
    std::optional<uint32_t> addressAt(const QPoint &pos) const;
    std::optional<uint32_t> valueAt(uint32_t address) const;
    void moveCursor(int64_t to);
    void updateScroll();
    void finishEdit(bool write);

    Format m_format = Format::Bytes;
    bool m_live = false;
    uint32_t m_cursor = 0x20000000;
    bool m_espressif = false;
    std::unordered_map<uint32_t, Word> m_words;
    std::unordered_map<uint32_t, bool> m_blocks; // whether they can be read
    QLineEdit *m_editor;
};

class MemoryPanel : public QWidget {
    Q_OBJECT
public:
    explicit MemoryPanel(QWidget *parent = nullptr);

    MemoryView *view() const { return m_view; }
    QLineEdit *address() const { return m_address; }
    // Turns what was typed into an address, or throws std::runtime_error.
    std::function<uint32_t(const QString &)> resolve;
    bool open(const QString &expression);

    // What is in view is read once, and only over and over if this is on.
    bool updating() const;
    void setUpdating(bool on);
    double rate() const; // as for probe::Refresher
    void setRate(double perSecond); // one of those on offer
    void show(const probe::Refresher::Update &update);
    void idle(); // nothing is being read
    QString status() const;

signals:
    void rateChanged();
    void againRequested();

private:
    void updateNote();

    MemoryView *m_view;
    QLineEdit *m_address;
    QComboBox *m_format;
    QLabel *m_note, *m_status;
    QCheckBox *m_update;
    QComboBox *m_rate;
    QElapsedTimer m_since;
    size_t m_rounds = 0;
};
