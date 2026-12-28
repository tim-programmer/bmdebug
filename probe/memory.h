// Access to target memory, however the target is connected.
#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace probe {

using Bytes = std::vector<uint8_t>;

class Memory {
public:
    virtual ~Memory() = default;

    // A run of consecutive words to read, or one word to write.
    struct Op {
        uint32_t address;
        uint32_t words = 1;
        bool write = false;
        uint32_t value = 0;
    };
    // Carries out the operations in order, in as few round trips as possible. Returns
    // everything that was read.
    virtual std::vector<uint32_t> batch(std::span<const Op> ops) = 0;

    // Other words to read in between the samples of repeat().
    class Errands {
    public:
        virtual ~Errands() = default;
        // The next few words, in ascending order, or none. May be called again before the
        // outcome is known. Outcomes come in the same order. A word costs one transfer if it
        // follows on from the last one, and otherwise two; `limit` is for their sum.
        virtual std::vector<uint32_t> next(size_t limit) = 0;
        virtual void done(std::span<const uint32_t> values) = 0;
        virtual void failed() = 0;  // one of the words cannot be read; later ones were not
        virtual void dropped() = 0; // whatever has no outcome yet was not read
    };

    // Reads the same words over and over, as fast as the connection allows. `onSamples`
    // gets one or more whole samples at a time, and returns false to stop. With `prompt` it
    // stops within about a millisecond where possible, at some cost in speed. Errands are
    // kept so short that samples stay nearly evenly spaced. If one fails, this returns early.
    virtual void repeat(std::span<const uint32_t> addrs,
                        const std::function<bool(std::span<const uint32_t>)> &onSamples,
                        bool prompt = false, Errands *errands = nullptr) = 0;

    // Any address and length. Reads may fetch whole words around what was asked for.
    virtual Bytes readBytes(uint32_t addr, uint32_t size) = 0;
    virtual void writeBytes(uint32_t addr, std::span<const uint8_t> data) = 0;

    virtual uint32_t read32(uint32_t addr)
    {
        const Op op{addr};
        return batch({&op, 1}).at(0);
    }
    virtual void write32(uint32_t addr, uint32_t value) = 0; // throws if the write faults

    // After a failed access, some connections refuse everything until this is called.
    virtual void clearErrors() { }
};

} // namespace probe
