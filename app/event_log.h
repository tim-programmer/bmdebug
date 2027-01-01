// Makes out of the firmware's events who had the core when, and keeps count.
#pragma once
#include "probe/sysview.h"

#include <QDataStream>
#include <QObject>
#include <QString>
#include <deque>
#include <map>
#include <set>

class EventLog {
public:
    enum class What : uint8_t { Unknown, Paused, Interrupt, Task, Timer, Idle, Scheduler, Mark, Threads }; // snapshots have these numbers
    using Key = uint64_t; // what, and which
    static Key key(What what, uint32_t id = 0) { return uint64_t(what) << 32 | id; }
    static What what(Key k) { return What(k >> 32); }
    static uint32_t id(Key k) { return uint32_t(k); }

    struct Run { // until the next one begins
        double begin;
        Key key;
    };
    struct Span {
        double begin, end;
        Key key;
    };
    struct Note {
        enum class Level { Mark, Message, Warning, Error, Lost } level;
        double time;
        QString text;
    };
    struct Stats {
        uint64_t count = 0;
        double total = 0;                    // seconds that it had the core itself
        double longest = 0, longestAt = 0;   // from start to end, with what came in between
        double longestWait = 0, longestWaitAt = 0; // tasks: ready to run, but something else did
    };

    void add(const std::vector<probe::TargetEvent> &events);
    void clear();     // everything but names
    void startOver(); // the numbers only
    // Only what came after `from` can still be seen then. Numbers, names and notes stay.
    void forgetBefore(double from);
    // For looking at only: what comes after it cannot be added.
    void write(QDataStream &s) const;
    bool read(QDataStream &s); // false if that cannot be right

    const std::deque<Run> &runs() const { return m_runs; }     // in order of time
    const std::deque<Span> &waits() const { return m_waits; }  // in order of `end`
    const std::deque<Span> &marked() const { return m_marked; } // from MarkStart to MarkStop. The same
    const std::deque<Note> &notes() const { return m_notes; }
    uint64_t notesBefore() const { return m_notesGone; } // that are not kept any more
    const std::map<Key, Stats> &stats() const { return m_stats; }
    double known() const { return m_known; } // seconds in which it is known who had the core
    double end() const { return m_end; } // time of the last event
    uint64_t lost() const { return m_lost; }
    uint64_t events() const { return m_events; }

    void setName(Key k, const QString &name); // if the firmware gives none
    bool named(Key k) const { return m_names.contains(k) || m_guessed.contains(k); }
    void forgetNames() { m_names.clear(); m_guessed.clear(); } // the program is another one
    QString name(Key k) const;
    std::vector<uint32_t> unnamedInterrupts() const;
    static QString handledBy(QString handler); // the interrupt, by the name of its function
    // What there is to show, from top to bottom.
    std::vector<Key> rows() const;

private:
    struct Active {
        Key key;
        double begin;
        bool whole = true; // `begin` is right, and there was no pause
    };
    Key current() const;
    void changed(double t); // something else may have the core from now on
    void setBase(Key k, double t);
    void ended(const Active &a, double t);
    void waitEnds(uint32_t task, double t);

    std::deque<Run> m_runs;
    std::deque<Span> m_waits, m_marked;
    std::deque<Note> m_notes;
    uint64_t m_notesGone = 0, m_lost = 0, m_events = 0;
    std::map<Key, Stats> m_stats;
    std::map<Key, QString> m_names, m_guessed; // the latter by setName()
    std::map<uint32_t, uint32_t> m_priorities;
    std::set<Key> m_seen;
    double m_known = 0, m_end = 0;

    Active m_base{key(What::Unknown), 0, false}; // the task
    std::vector<Active> m_stack; // interrupts
    std::optional<Active> m_timer; // a timer's function in task m_timerTask
    Key m_timerTask = 0;
    bool m_paused = false, m_scheduling = false; // after an interrupt, until a task runs
    std::map<uint32_t, bool> m_ready;    // tasks, as far as known
    std::map<uint32_t, Active> m_waiting; // those that are ready and do not run
    std::map<uint32_t, double> m_markStarts;
};
