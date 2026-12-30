// What the readers of several kernels share: fields by name, and texts that a pointer leads to.
#pragma once
#include "probe/rtos.h"
#include "probe/stack_use.h"

#include <cstring>
#include <map>

namespace probe {

class RtosReader : public Rtos {
protected:
    explicit RtosReader(const Program &program) : m_program(program) { }

    static constexpr uint32_t kNameSize = 32;
    static constexpr size_t kMaxTasks = 256;
    static constexpr uint32_t kStackWords = 96;   // read per round to check how much was ever used
    static constexpr unsigned kForgotten = 30;    // rounds until a task that is gone is forgotten
    static constexpr unsigned kSure = 3;          // rounds that make no sense, until that is said

    static bool isMemory(uint32_t a) { return !(a & 3) && isText(a); }
    static bool isText(uint32_t a) { return (a >= 0x400 && a < 0x40000000) || (a >= 0x60000000 && a < 0xA0000000); }

    std::optional<TypeInfo::Member> field(int id, const std::string &name) const
    {
        for (const auto &m : m_program.types[size_t(id)].members)
            if (m.name == name)
                return m;
        return std::nullopt;
    }
    uint32_t address(const std::string &variable) const
    {
        const auto n = m_program.node(variable);
        return n ? n->address : 0;
    }
    static std::optional<uint32_t> word(const Snapshot &s, uint32_t a)
    {
        uint32_t v = 0;
        if (!a || s.read(a, 4, reinterpret_cast<uint8_t *>(&v)) != Snapshot::Result::Ok)
            return std::nullopt;
        return v;
    }
    static std::optional<uint8_t> byte(const Snapshot &s, uint32_t a)
    {
        uint8_t v = 0;
        if (!a || s.read(a, 1, &v) != Snapshot::Result::Ok)
            return std::nullopt;
        return v;
    }

    // The text that a pointer leads to. Nothing until it was read, and asks for it if it is new.
    std::optional<std::string> nameFrom(uint32_t at)
    {
        return isText(at) ? m_texts.try_emplace(at).first->second : std::string();
    }
    void addTexts(std::vector<uint32_t> &words) const
    {
        for (const auto &[at, text] : m_texts)
            if (!text)
                for (uint32_t a = at & ~3u; a < at + kNameSize; a += 4)
                    words.push_back(a);
    }
    void updateTexts(const Snapshot &s)
    {
        for (auto &[at, text] : m_texts)
            if (!text)
                text = textAt(s, at);
    }
    static void addScan(const StackUse &use, std::vector<uint32_t> &words)
    {
        for (const auto &[from, count] : use.scan)
            for (uint32_t i = 0; i < count; i++)
                words.push_back(from + 4 * i);
    }
    // For every one of so many tasks.
    static uint32_t stackShare(size_t tasks) { return std::max<uint32_t>(4, kStackWords / uint32_t(std::max<size_t>(1, tasks))); }

    void reset()
    {
        m_texts.clear();
        m_tasks.clear();
        m_hints.clear();
        m_doubt.clear();
        m_started = m_complete = m_filled = false;
        m_odd = 0;
    }

    const Program &m_program;
    std::map<uint32_t, std::optional<std::string>> m_texts;
    bool m_filled = false; // new stacks are
    unsigned m_odd = 0;    // rounds in a row that made no sense

private:
    static std::optional<std::string> textAt(const Snapshot &s, uint32_t at)
    {
        std::string text;
        for (uint32_t i = 0; i < kNameSize; i++) {
            uint8_t c = 0;
            const auto r = s.read(at + i, 1, &c);
            if (r == Snapshot::Result::Missing)
                return std::nullopt;
            if (r != Snapshot::Result::Ok || !c)
                break;
            text += c < 0x20 ? '?' : char(c);
        }
        return text;
    }
};

} // namespace probe
