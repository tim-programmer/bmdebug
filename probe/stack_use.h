// How much of a task's stack was ever used, found bit by bit while the program runs.
#pragma once
#include "probe/values.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace probe {

// Unused stack still holds the pattern it was filled with. A search finds where that ends, but it
// may take a gap in the used part for the end. So a slower pass from the far end checks every word.
struct StackUse {
    uint32_t stack = 0;  // its lowest address
    uint32_t used = 0;   // the lowest address known to have been used
    uint32_t unused = 0; // the search goes on between here and there
    uint32_t next = 0;   // where the slow pass is
    std::vector<std::pair<uint32_t, uint32_t>> scan; // address and words, asked for this round

    bool settled() const { return used <= unused + 4; }

    void begin(uint32_t lowest, uint32_t top)
    {
        stack = unused = next = lowest;
        used = top;
        scan.clear();
    }

    // Takes in what was asked for. Returns whether the lowest word was seen to hold the pattern.
    bool look(const Snapshot &s, uint32_t fill)
    {
        bool filled = false;
        for (const auto &[from, count] : scan)
            for (uint32_t i = 0; i < count; i++) {
                const uint32_t a = from + 4 * i;
                uint32_t v = 0;
                if (a >= used || s.read(a, 4, reinterpret_cast<uint8_t *>(&v)) != Snapshot::Result::Ok)
                    break;
                if (v != fill) {
                    used = a;
                    unused = std::min(unused, stack); // there may be more before it
                    break;
                }
                filled |= a == stack;
                unused = std::max(unused, a);
                if (a == next)
                    next = a + 4;
            }
        scan.clear();
        if (next >= used)
            next = stack;
        return filled;
    }

    // What to read next, with `each` words for the slow pass.
    void plan(uint32_t each)
    {
        constexpr uint32_t kProbes = 7; // words tried at once in the search
        if (used <= stack)
            return;
        scan.push_back({next, std::min(each, (used - next) / 4)});
        const uint32_t left = (used - unused) / 4;
        if (!settled())
            for (uint32_t i = 1; i <= std::min(kProbes, left - 1); i++)
                scan.push_back({unused + 4 * uint32_t(uint64_t(left) * i / (std::min(kProbes, left - 1) + 1)), 1});
        // Where it would grow next.
        const uint32_t below = std::min(4u, (used - stack) / 4);
        scan.push_back({used - 4 * below, below});
    }
};

} // namespace probe
