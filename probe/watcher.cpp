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

} // namespace probe
