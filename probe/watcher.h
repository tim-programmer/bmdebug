// Reads words for display now and then, without getting in the way of sampling.
#pragma once
#include "probe/memory.h"
#include "probe/values.h"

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

} // namespace probe
