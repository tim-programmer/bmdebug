#include "probe/watcher.h"

#include <algorithm>
#include <numeric>
#include <utility>

namespace probe {

void Watcher::request(std::vector<uint32_t> words)
{
    std::sort(words.begin(), words.end());
    words.erase(std::unique(words.begin(), words.end()), words.end());
    const std::lock_guard lock(m_mutex);
    if (!m_words.empty() || words.empty())
        return;
    m_words = std::move(words);
    m_single = 0;
}

bool Watcher::busy() const
{
    const std::lock_guard lock(m_mutex);
    return !m_words.empty();
}

std::optional<Snapshot> Watcher::take()
{
    const std::lock_guard lock(m_mutex);
    if (m_words.empty() || m_values.size() < m_words.size())
        return std::nullopt;
    return Snapshot(std::exchange(m_words, {}), std::exchange(m_values, {}), std::exchange(m_ok, {}));
}

void Watcher::clear()
{
    const std::lock_guard lock(m_mutex);
    m_words.clear();
    m_values.clear();
    m_ok.clear();
    m_ignore += m_flying.size();
    m_flying.clear();
}

std::vector<uint32_t> Watcher::next(size_t limit)
{
    const std::lock_guard lock(m_mutex);
    const size_t at = std::accumulate(m_flying.begin(), m_flying.end(), m_values.size());
    if (at >= m_words.size() || limit == 0)
        return {};
    // Words that follow each other tend to belong together, so such a run is only split if it
    // is too long by itself.
    size_t n = 0, cost = 0;
    while (at + n < m_words.size()) {
        size_t run = 1;
        while (at + n + run < m_words.size() && m_words[at + n + run] == m_words[at + n] + 4 * run)
            run++;
        if (cost + run + 1 > limit) {
            if (n == 0)
                n = std::clamp<size_t>(limit - 1, 1, run);
            break;
        }
        n += run;
        cost += run + 1;
    }
    if (at < m_single)
        n = 1;
    m_flying.push_back(n);
    const auto first = m_words.begin() + ptrdiff_t(at);
    return {first, first + ptrdiff_t(n)};
}

void Watcher::done(std::span<const uint32_t> values)
{
    const std::lock_guard lock(m_mutex);
    if (m_ignore > 0) {
        m_ignore--;
        return;
    }
    if (m_flying.empty() || m_flying.front() != values.size())
        return;
    m_flying.pop_front();
    m_values.insert(m_values.end(), values.begin(), values.end());
    m_ok.resize(m_values.size(), true);
}

void Watcher::failed()
{
    const std::lock_guard lock(m_mutex);
    const size_t n = m_ignore || m_flying.empty() ? 0 : m_flying.front();
    m_ignore = 0;
    m_flying.clear();
    if (n > 1) {
        m_single = m_values.size() + n;
    } else if (n == 1) {
        m_values.push_back(0);
        m_ok.resize(m_values.size(), false);
    }
}

void Watcher::dropped()
{
    const std::lock_guard lock(m_mutex);
    m_ignore = 0;
    m_flying.clear();
}

void Watcher::finish(Memory &memory)
{
    dropped();
    for (;;) {
        const auto words = next(128);
        if (words.empty())
            return;
        std::vector<Memory::Op> ops;
        for (size_t i = 0; i < words.size(); i++) {
            if (i > 0 && words[i] == words[i - 1] + 4)
                ops.back().words++;
            else
                ops.push_back({words[i]});
        }
        try {
            done(memory.batch(ops));
        } catch (const std::exception &) {
            memory.clearErrors();
            memory.read32(0xE000ED00); // CPUID: throws if it is the connection that failed
            failed();
        }
    }
}

Refresher::Refresher() : m_queue([this] {
    std::vector<Memory::Errands *> all;
    for (auto &w : m_rounds)
        all.push_back(&w);
    return all;
}()) { }

void Refresher::forget()
{
    for (auto *w : m_begun)
        w->clear();
    m_begun.clear();
}

void Refresher::set(std::vector<uint32_t> words, double perSecond)
{
    std::sort(words.begin(), words.end());
    words.erase(std::unique(words.begin(), words.end()), words.end());
    const std::lock_guard lock(m_mutex);
    if (words == m_words && perSecond == m_rate)
        return;
    if (words != m_words) {
        m_words = std::move(words);
        forget();
    }
    m_rate = perSecond;
    m_wanted = !m_words.empty();
    m_due = Clock::now();
}

void Refresher::again()
{
    const std::lock_guard lock(m_mutex);
    forget(); // that round may have begun before
    m_wanted = !m_words.empty();
    m_due = Clock::now();
}

void Refresher::clear()
{
    again();
    const std::lock_guard lock(m_mutex);
    m_values.clear();
    m_update.reset();
}

// Takes in a round that is complete, and begins the next one if it is time for that.
void Refresher::turn()
{
    while (!m_begun.empty()) {
        auto s = m_begun.front()->take();
        if (!s)
            break;
        m_begun.pop_front();
        if (!m_update)
            m_update.emplace();
        std::map<uint32_t, uint32_t> now;
        for (const uint32_t a : m_words) {
            uint8_t b[4];
            if (s->read(a, 4, b) != Snapshot::Result::Ok)
                continue;
            const uint32_t v = uint32_t(b[0] | b[1] << 8 | b[2] << 16) | uint32_t(b[3]) << 24;
            now.emplace_hint(now.end(), a, v);
            if (const auto old = m_values.find(a); old != m_values.end() && old->second != v)
                m_update->changed.push_back(a);
        }
        m_values = std::move(now);
        auto &changed = m_update->changed;
        std::sort(changed.begin(), changed.end());
        changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
        m_update->latest = std::move(*s);
        m_update->rounds++;
        m_update->bytes += 4 * m_words.size();
    }
    const auto now = Clock::now();
    if (m_words.empty() || !ready() || (m_rate == kOnce ? !m_wanted : now < m_due))
        return;
    m_wanted = false;
    if (m_rate != kOnce) { // rounds that took too long are not made up for
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1 / m_rate));
        m_due = std::max(m_due + period, now - period);
    }
    for (auto &w : m_rounds)
        if (!w.busy()) {
            w.request(m_words);
            m_begun.push_back(&w);
            return;
        }
}

void Refresher::done(std::span<const uint32_t> values)
{
    const std::lock_guard lock(m_mutex);
    m_queue.done(values);
}

void Refresher::failed()
{
    const std::lock_guard lock(m_mutex);
    m_queue.failed();
}

void Refresher::dropped()
{
    const std::lock_guard lock(m_mutex);
    m_queue.dropped();
}

std::optional<Refresher::Update> Refresher::take()
{
    const std::lock_guard lock(m_mutex);
    return std::exchange(m_update, std::nullopt);
}

std::vector<uint32_t> Refresher::next(size_t limit) { return next(limit, limit); }

std::vector<uint32_t> Refresher::next(size_t limit, size_t most)
{
    const std::lock_guard lock(m_mutex);
    turn();
    return m_queue.next(m_rate >= kFast ? most : limit);
}

void Refresher::finish(Memory &memory)
{
    {
        const std::lock_guard lock(m_mutex);
        m_queue.dropped();
        turn();
    }
    for (auto &w : m_rounds) // not under the lock, as this takes its time
        w.finish(memory);
    const std::lock_guard lock(m_mutex);
    turn();
}

double Refresher::wait() const
{
    const std::lock_guard lock(m_mutex);
    if (m_words.empty() || (m_rate == kOnce && !m_wanted && m_begun.empty()))
        return 1e9;
    return m_rate == kOnce || !m_begun.empty() ? 0 : std::max(0.0, std::chrono::duration<double>(m_due - Clock::now()).count());
}

std::vector<uint32_t> ErrandQueue::next(size_t limit, size_t most)
{
    for (size_t i = 0; i < m_all.size(); i++) {
        const size_t at = i == 0 ? 0 : 1 + (m_last + i - 1) % (m_all.size() - 1);
        auto words = m_all[at]->next(limit, most);
        if (words.empty())
            continue;
        if (at)
            m_last = at;
        m_flying.push_back(m_all[at]);
        return words;
    }
    return {};
}

void ErrandQueue::done(std::span<const uint32_t> values)
{
    if (m_flying.empty())
        return;
    m_flying.front()->done(values);
    m_flying.pop_front();
}

void ErrandQueue::failed()
{
    auto *first = m_flying.empty() ? nullptr : m_flying.front();
    m_flying.clear();
    for (auto *e : m_all)
        e == first ? e->failed() : e->dropped();
}

void ErrandQueue::dropped()
{
    m_flying.clear();
    for (auto *e : m_all)
        e->dropped();
}

} // namespace probe
