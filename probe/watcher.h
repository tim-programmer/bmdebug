// Reads words for display now and then, without getting in the way of sampling.
#pragma once
#include "probe/memory.h"
#include "probe/values.h"

#include <array>
#include <chrono>
#include <map>
#include <span>
#include <deque>
#include <mutex>
#include <optional>
#include <vector>

namespace probe {

// One round at a time: request() words, then take() their values once all are in. Those two
// may be called from any thread, and the rest only by whoever does the reading.
class Watcher final : public Memory::Errands {
public:
    // Aligned addresses, in any order. Does nothing while a round is under way.
    void request(std::vector<uint32_t> words);
    bool busy() const;
    std::optional<Snapshot> take();
    void clear();

    using Errands::next;
    std::vector<uint32_t> next(size_t limit) override;
    void done(std::span<const uint32_t> values) override;
    void failed() override;
    void dropped() override;

    // Reads whatever is left of the round in one go. Throws only if the connection is gone.
    void finish(Memory &memory);

private:
    mutable std::mutex m_mutex;
    std::vector<uint32_t> m_words, m_values;
    std::vector<bool> m_ok;
    std::deque<size_t> m_flying; // sizes of what next() gave out, following on from m_values
    size_t m_ignore = 0;         // how many of the next outcomes belong to an earlier round
    size_t m_single = 0; // up to here, read one at a time to find the bad one
};

// Several that take turns. The first one goes before the others.
class ErrandQueue final : public Memory::Errands {
public:
    explicit ErrandQueue(std::vector<Memory::Errands *> all) : m_all(std::move(all)) { }
    std::vector<uint32_t> next(size_t limit) override { return next(limit, limit); }
    std::vector<uint32_t> next(size_t limit, size_t most) override;
    void done(std::span<const uint32_t> values) override;
    void failed() override;
    void dropped() override;

private:
    std::vector<Memory::Errands *> m_all;
    std::deque<Memory::Errands *> m_flying; // whose turn it was
    size_t m_last = 0;
};

// Reads the same words at a rate of its own, or once.
class Refresher final : public Memory::Errands {
public:
    Refresher();
    static constexpr double kOnce = 0, kMost = 1e9; // or a number of times per second
    // Words as for Watcher, none to stop. Starts at once if anything is different.
    void set(std::vector<uint32_t> words, double perSecond);
    void again(); // reads them once more, even if that was all
    struct Update {
        Snapshot latest;
        std::vector<uint32_t> changed; // words that did so in any of the rounds, in ascending order
        size_t rounds = 0, bytes = 0;
    };
    std::optional<Update> take(); // what there was since the last time, if anything

    std::vector<uint32_t> next(size_t limit) override;
    std::vector<uint32_t> next(size_t limit, size_t most) override;
    void done(std::span<const uint32_t> values) override;
    void failed() override;
    void dropped() override;
    void finish(Memory &memory); // the round that is due, if one is
    void clear();                // a new connection
    double wait() const;         // seconds until there is something to do

private:
    using Clock = std::chrono::steady_clock;
    void turn();
    void forget(); // the rounds under way
    bool ready() const { return m_begun.size() < (m_rate >= kFast ? m_rounds.size() : 1); }

    mutable std::mutex m_mutex;
    static constexpr double kFast = 50;
    // Outcomes can come well after their packets were sent, so when it has to be fast there are
    // several rounds on their way.
    std::array<Watcher, 8> m_rounds;
    ErrandQueue m_queue;
    std::deque<Watcher *> m_begun; // in order
    std::vector<uint32_t> m_words;
    double m_rate = kOnce;
    bool m_wanted = false; // another round
    Clock::time_point m_due;
    std::map<uint32_t, uint32_t> m_values; // of the last round
    std::optional<Update> m_update;
};

} // namespace probe
