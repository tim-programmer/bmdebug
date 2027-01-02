// Access to target memory, however the target is connected.
#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <stdexcept>
#include <vector>

namespace probe {

using Bytes = std::vector<uint8_t>;
class FlashServer;

// An access that never ends. It blocks every later one, until the target's reset pin is used.
class BusStuck : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The connection only allows reading, whatever the address.
class ReadOnly : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The chip has this core, but it does not answer: another core has not started it, or keeps it in reset.
class CoreOff : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// The cores that this connection is for are switched off, as the chip has changed from Arm to RISC-V ones or back. It takes a new connection.
class CoresChanged : public CoreOff {
public:
    using CoreOff::CoreOff;
};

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
        // Those in a hurry can have up to `most` instead, at the cost of evenly spaced samples.
        virtual std::vector<uint32_t> next(size_t limit, size_t /*most*/) { return next(limit); }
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

    // The same, where each sample starts with what the word at `clock` was as the others were read. That is a counter that runs steadily,
    // so a connection can read it less often and work out the values in between.
    virtual void repeatTimed(uint32_t clock, std::span<const uint32_t> addrs, const std::function<bool(std::span<const uint32_t>)> &onSamples,
                             bool prompt = false, Errands *errands = nullptr)
    {
        std::vector<uint32_t> all{clock};
        all.insert(all.end(), addrs.begin(), addrs.end());
        repeat(all, onSamples, prompt, errands);
    }

    // While repeat() calls `onSamples`: when those samples were taken, in seconds by a timer of the chip that starts anywhere.
    // Empty if there is no such timer, or the samples have one of their own.
    virtual std::span<const double> times() const { return {}; }

    // Whether repeat() returns soon after the core has halted or was reset.
    virtual bool seesHalts() const { return false; }

    // Any address and length. Reads may fetch whole words around what was asked for.
    virtual Bytes readBytes(uint32_t addr, uint32_t size) = 0;
    // Aligned runs of 1, 2 or 4 bytes are written in one access of that size.
    virtual void writeBytes(uint32_t addr, std::span<const uint8_t> data) = 0;
    // Exactly 1, 2 or 4 aligned bytes in one access, as registers may need. Through a GDB
    // server, that is up to the server.
    virtual uint32_t readUnit(uint32_t addr, uint32_t size)
    {
        uint32_t value = 0;
        const Bytes bytes = readBytes(addr, size);
        for (size_t i = 0; i < bytes.size(); i++)
            value |= uint32_t(bytes[i]) << (8 * i);
        return value;
    }

    virtual uint32_t read32(uint32_t addr)
    {
        const Op op{addr};
        return batch({&op, 1}).at(0);
    }
    virtual void write32(uint32_t addr, uint32_t value) = 0; // throws if the write faults

    // After a failed access, some connections refuse everything until this is called.
    virtual void clearErrors() { }
    // Throws if it is the connection that failed, and not just one address.
    virtual bool isRam(uint32_t address) const { return address >= 0x20000000 && address < 0x40000000; }
    virtual void check() { read32(0xE000ED00); } // CPUID
    // After a failure: more about it for the log, to go after its message. May be empty. Never throws.
    virtual std::string condition() { return {}; }
    // Puts what went back and forth lately into the log, for when something makes no sense.
    virtual void explain() { }

    // If whatever is in between can program the flash by itself, see probe/flash.h.
    virtual FlashServer *flashServer() { return nullptr; }
};

} // namespace probe
