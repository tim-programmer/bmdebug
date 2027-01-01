#include "app/event_log.h"

#include <algorithm>
#include <cmath>

using Kind = probe::TargetEvent::Kind;

namespace {

constexpr size_t kMostRuns = 1 << 20, kMostSpans = 1 << 19, kMostNotes = 10'000;

template <typename T> void put(std::deque<T> &all, T value, size_t most)
{
    all.push_back(std::move(value));
    if (all.size() > most)
        all.pop_front();
}

} // namespace

void EventLog::clear()
{
    EventLog fresh;
    fresh.m_names = std::move(m_names);
    fresh.m_guessed = std::move(m_guessed);
    fresh.m_priorities = std::move(m_priorities);
    *this = std::move(fresh);
}

void EventLog::startOver()
{
    m_stats.clear();
    m_known = 0;
    m_lost = m_events = 0;
}

void EventLog::forgetBefore(double from)
{
    while (m_runs.size() > 1 && m_runs[1].begin <= from)
        m_runs.pop_front();
    if (!m_runs.empty())
        m_runs.front().begin = std::max(m_runs.front().begin, std::min(from, m_end));
    for (auto *spans : {&m_waits, &m_marked})
        while (!spans->empty() && spans->front().end < from)
            spans->pop_front();
}

void EventLog::write(QDataStream &s) const
{
    s << m_known << m_end << quint64(m_notesGone) << quint64(m_lost) << quint64(m_events);
    s << quint32(m_runs.size());
    for (const Run &r : m_runs)
        s << r.begin << quint64(r.key);
    for (const auto *spans : {&m_waits, &m_marked}) {
        s << quint32(spans->size());
        for (const Span &x : *spans)
            s << x.begin << x.end << quint64(x.key);
    }
    s << quint32(m_notes.size());
    for (const Note &n : m_notes)
        s << quint8(n.level) << n.time << n.text;
    s << quint32(m_stats.size());
    for (const auto &[k, x] : m_stats)
        s << quint64(k) << quint64(x.count) << x.total << x.longest << x.longestAt << x.longestWait << x.longestWaitAt;
    for (const auto *names : {&m_names, &m_guessed}) {
        s << quint32(names->size());
        for (const auto &[k, name] : *names)
            s << quint64(k) << name;
    }
    s << quint32(m_priorities.size());
    for (const auto &[task, priority] : m_priorities)
        s << quint32(task) << quint32(priority);
    s << quint32(m_seen.size());
    for (const Key k : m_seen)
        s << quint64(k);
}

bool EventLog::read(QDataStream &s)
{
    EventLog log;
    bool good = true;
    const auto number = [&] {
        double x = 0;
        s >> x;
        good = good && std::isfinite(x);
        return x;
    };
    const auto whole = [&] {
        quint64 x = 0;
        s >> x;
        return uint64_t(x);
    };
    const auto anyKey = [&] {
        const Key k = whole();
        good = good && k >> 32 <= uint64_t(What::Threads);
        return k;
    };
    const auto each = [&](size_t most, auto one) {
        quint32 count = 0;
        s >> count;
        good = good && count <= most;
        for (quint32 i = 0; i < count && good; i++) {
            one();
            good = good && s.status() == QDataStream::Ok;
        }
    };
    log.m_known = number();
    log.m_end = number();
    log.m_notesGone = whole();
    log.m_lost = whole();
    log.m_events = whole();
    each(kMostRuns, [&] {
        const double begin = number();
        good = good && begin <= log.m_end && (log.m_runs.empty() || begin >= log.m_runs.back().begin);
        log.m_runs.push_back({begin, anyKey()});
    });
    for (auto *spans : {&log.m_waits, &log.m_marked})
        each(kMostSpans, [&] {
            const double begin = number(), end = number();
            good = good && begin <= end && (spans->empty() || end >= spans->back().end);
            spans->push_back({begin, end, anyKey()});
        });
    each(kMostNotes, [&] {
        quint8 level = 0;
        s >> level;
        const double time = number();
        QString text;
        s >> text;
        good = good && level <= quint8(Note::Level::Lost) && (log.m_notes.empty() || time >= log.m_notes.back().time);
        log.m_notes.push_back({Note::Level(level), time, text});
    });
    constexpr size_t kMostKeys = 1 << 20;
    each(kMostKeys, [&] {
        Stats &x = log.m_stats[anyKey()];
        x.count = whole();
        for (double *field : {&x.total, &x.longest, &x.longestAt, &x.longestWait, &x.longestWaitAt})
            *field = number();
    });
    for (auto *names : {&log.m_names, &log.m_guessed})
        each(kMostKeys, [&] {
            const Key k = anyKey();
            s >> (*names)[k];
        });
    each(kMostKeys, [&] {
        quint32 task = 0, priority = 0;
        s >> task >> priority;
        log.m_priorities[task] = priority;
    });
    each(kMostKeys, [&] { log.m_seen.insert(anyKey()); });
    if (!good || s.status() != QDataStream::Ok)
        return false;
    *this = std::move(log);
    return true;
}

EventLog::Key EventLog::current() const
{
    if (m_paused)
        return key(What::Paused);
    if (!m_stack.empty())
        return m_stack.back().key;
    if (m_scheduling)
        return key(What::Scheduler);
    return m_timer && m_timerTask == m_base.key ? m_timer->key : m_base.key;
}

void EventLog::changed(double t)
{
    const Key k = current();
    if (!m_runs.empty()) {
        const Run &last = m_runs.back();
        if (last.key == k)
            return;
        if (what(last.key) > What::Paused) {
            m_stats[last.key].total += t - last.begin;
            m_known += t - last.begin;
        }
    }
    put(m_runs, {t, k}, kMostRuns);
    if (what(k) > What::Paused)
        m_seen.insert(k);
}

void EventLog::ended(const Active &a, double t)
{
    if (what(a.key) <= What::Paused || !a.whole)
        return;
    Stats &s = m_stats[a.key];
    if (t - a.begin > s.longest) {
        s.longest = t - a.begin;
        s.longestAt = a.begin;
    }
}

void EventLog::waitEnds(uint32_t task, double t)
{
    const auto it = m_waiting.find(task);
    if (it == m_waiting.end())
        return;
    const Active a = it->second;
    m_waiting.erase(it);
    put(m_waits, {a.begin, t, a.key}, kMostSpans);
    Stats &s = m_stats[a.key];
    if (a.whole && t - a.begin > s.longestWait) {
        s.longestWait = t - a.begin;
        s.longestWaitAt = a.begin;
    }
}

void EventLog::setBase(Key k, double t)
{
    if (k == m_base.key)
        return;
    // After the scheduler has run, the same task often goes on.
    const Active old = m_base;
    m_base = {k, t};
    if (what(old.key) == What::Unknown)
        m_base.whole = what(k) != What::Unknown;
    ended(old, t);
    if (what(k) > What::Paused)
        m_stats[k].count++;
    if (what(old.key) == What::Task) {
        const auto r = m_ready.find(id(old.key));
        if (r != m_ready.end() && r->second)
            m_waiting.try_emplace(id(old.key), Active{old.key, t});
    }
    if (what(k) == What::Task) {
        m_ready[id(k)] = true;
        waitEnds(id(k), t);
    }
}

void EventLog::add(const std::vector<probe::TargetEvent> &events)
{
    for (const auto &e : events) {
        const double t = e.time;
        m_events += e.kind != Kind::Lost && e.kind != Kind::Threads && e.kind != Kind::Paused && e.kind != Kind::Resumed;
        const auto note = [&](Note::Level level, QString text) {
            m_notesGone += m_notes.size() == kMostNotes;
            put(m_notes, {level, t, std::move(text)}, kMostNotes);
        };
        const QString text = QString::fromUtf8(e.text);
        const Key task = key(What::Task, e.id);
        switch (e.kind) {
        case Kind::Lost:
            m_lost += e.value;
            note(Note::Level::Lost, e.value ? QObject::tr("%L1 events were lost").arg(e.value) : QObject::tr("Some events were lost"));
            m_stack.clear();
            m_scheduling = false;
            m_timer.reset();
            m_base = {key(What::Unknown), t, false};
            m_ready.clear();
            m_waiting.clear();
            m_markStarts.clear();
            break;
        case Kind::Started: break;
        case Kind::InterruptEnter: {
            const Key k = key(What::Interrupt, e.id);
            m_stack.push_back({k, t});
            m_stats[k].count++;
            break;
        }
        case Kind::InterruptExit:
        case Kind::InterruptToScheduler:
            if (m_stack.empty())
                break; // its start was lost
            ended(m_stack.back(), t);
            m_stack.pop_back();
            m_scheduling = m_scheduling || e.kind == Kind::InterruptToScheduler;
            break;
        case Kind::TaskRuns:
        case Kind::Idle:
            m_stack.clear();
            m_scheduling = false;
            setBase(e.kind == Kind::Idle ? key(What::Idle) : task, t);
            break;
        case Kind::Threads:
            m_stack.clear();
            setBase(key(What::Threads), t);
            break;
        case Kind::TaskStops: setBase(key(What::Scheduler), t); break;
        case Kind::TaskReady:
            m_ready[e.id] = true;
            // FreeRTOS does not tell when a task begins to wait without a limit. But if it gets ready
            // now, it was not before, so what looked like waiting for the core was none.
            if (task != m_base.key)
                m_waiting.insert_or_assign(e.id, Active{task, t});
            break;
        case Kind::TaskWaits:
            m_ready[e.id] = false;
            m_waiting.erase(e.id);
            break;
        case Kind::TaskNamed:
            if (!text.isEmpty())
                m_names[task] = text;
            m_priorities[e.id] = e.value;
            break;
        case Kind::TaskEnded:
            m_ready[e.id] = false;
            m_waiting.erase(e.id);
            break;
        case Kind::TimerEnter:
            m_timer = Active{key(What::Timer, e.id), t};
            m_timerTask = m_base.key;
            m_stats[m_timer->key].count++;
            break;
        case Kind::TimerExit:
            if (m_timer)
                ended(*m_timer, t);
            m_timer.reset();
            break;
        case Kind::MarkNamed: m_names[key(What::Mark, e.id)] = text; break;
        case Kind::Mark: note(Note::Level::Mark, name(key(What::Mark, e.id))); break;
        case Kind::MarkStart: m_markStarts[e.id] = t; break;
        case Kind::MarkStop:
            if (const auto it = m_markStarts.find(e.id); it != m_markStarts.end()) {
                const Key k = key(What::Mark, e.id);
                m_seen.insert(k);
                put(m_marked, {it->second, t, k}, kMostSpans);
                Stats &s = m_stats[k];
                s.count++;
                s.total += t - it->second;
                ended({k, it->second}, t);
                m_markStarts.erase(it);
            }
            break;
        case Kind::InterruptNamed: m_names[key(What::Interrupt, e.id)] = text; break;
        case Kind::Message:
            note(e.value == 2 ? Note::Level::Error : e.value == 1 ? Note::Level::Warning : Note::Level::Message, text);
            break;
        case Kind::Paused:
            m_paused = true;
            for (auto &a : m_stack)
                a.whole = false;
            m_base.whole = false;
            if (m_timer)
                m_timer->whole = false;
            for (auto &[which, a] : m_waiting)
                a.whole = false;
            m_markStarts.clear();
            break;
        case Kind::Resumed: m_paused = false; break;
        }
        changed(t);
        m_end = std::max(m_end, t);
    }
}

void EventLog::setName(Key k, const QString &name)
{
    m_guessed[k] = name;
}

QString EventLog::name(Key k) const
{
    for (const auto *names : {&m_names, &m_guessed})
        if (const auto it = names->find(k); it != names->end())
            return it->second;
    switch (what(k)) {
    case What::Interrupt: return id(k) == 15 ? QStringLiteral("SysTick") : id(k) < 16 ? QObject::tr("Exception %1").arg(id(k)) : QObject::tr("IRQ %1").arg(id(k) - 16);
    case What::Task: return QStringLiteral("0x%1").arg(id(k), 8, 16, QLatin1Char('0'));
    case What::Timer: return QObject::tr("Timer 0x%1").arg(id(k), 8, 16, QLatin1Char('0'));
    case What::Idle: return QObject::tr("idle");
    case What::Scheduler: return QObject::tr("scheduler");
    case What::Mark: return QObject::tr("Mark %1").arg(id(k));
    case What::Paused: return QObject::tr("halted");
    case What::Threads: return QObject::tr("no interrupt");
    case What::Unknown: break;
    }
    return QObject::tr("unknown");
}

QString EventLog::handledBy(QString handler)
{
    for (const char *ending : {"_IRQHandler", "_DriverIRQHandler", "_Handler", "_isr", "_ISR"})
        if (handler.endsWith(QLatin1String(ending)) && handler.size() > qsizetype(qstrlen(ending)))
            handler.chop(qsizetype(qstrlen(ending)));
    return handler;
}

std::vector<uint32_t> EventLog::unnamedInterrupts() const
{
    std::vector<uint32_t> all;
    for (const Key k : m_seen)
        if (what(k) == What::Interrupt && !m_names.contains(k) && !m_guessed.contains(k))
            all.push_back(id(k));
    return all;
}

std::vector<EventLog::Key> EventLog::rows() const
{
    std::vector<Key> all(m_seen.begin(), m_seen.end());
    const auto urgency = [&](Key k) {
        const auto it = m_priorities.find(id(k));
        return what(k) == What::Task && it != m_priorities.end() ? -int64_t(it->second) : 0;
    };
    std::stable_sort(all.begin(), all.end(), [&](Key a, Key b) {
        return std::pair(what(a), urgency(a)) < std::pair(what(b), urgency(b));
    });
    return all;
}
