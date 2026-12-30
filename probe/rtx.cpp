// RTX5, the kernel behind Arm's CMSIS-RTOS2. Threads that are ready, that wait for some time and
// that wait forever are in three lists. Each control block says itself what it is, and one that is
// no longer in use says so too. So a thread that is just between two lists is not lost.
#include "probe/rtos_reader.h"

#include <algorithm>
#include <cstdio>
#include <set>

namespace probe {
namespace {

using State = RtosTask::State;
constexpr uint32_t kFill = 0xCCCCCCCC; // the lowest word holds another number
constexpr uint32_t kForever = 0xFFFFFFFF;
constexpr uint8_t kThreadId = 0xF1, kLastId = 0xFA; // of control blocks

class Rtx final : public RtosReader {
public:
    explicit Rtx(const Program &program) : RtosReader(program)
    {
        const int thread = program.kernelTypes.at("osRtxThread_s");
        m_usable = true;
        const auto offset = [&](const char *name) -> uint32_t {
            const auto f = field(thread, name);
            m_usable &= f.has_value();
            return f ? f->offset : 0;
        };
        m_name = offset("name");
        m_next = offset("thread_next");
        m_previous = offset("thread_prev");
        m_delayNext = offset("delay_next");
        m_delayPrevious = offset("delay_prev");
        m_join = offset("thread_join");
        m_delay = offset("delay");
        m_priority = offset("priority"); // and priority_base, stack_frame, flags_options
        m_flags = offset("wait_flags");
        m_stack = offset("stack_mem");
        m_size = offset("stack_size");
        m_top = offset("sp");
        m_usable &= offset("id") == 0 && offset("state") == 1 && !(m_priority & 3) && offset("priority_base") == m_priority + 1 && offset("stack_frame") == m_priority + 2;
        if (const auto mutex = program.kernelTypes.find("osRtxMutex_s"); mutex != program.kernelTypes.end())
            if (const auto owner = field(mutex->second, "owner_thread"))
                m_owner = owner->offset;
        m_version = address("osRtxInfo.version");
        m_kernel = address("osRtxInfo.kernel.state");
        m_tick = address("osRtxInfo.kernel.tick");
        m_current = address("osRtxInfo.thread.run.curr");
        m_ready = address("osRtxInfo.thread.ready.thread_list");
        m_idle = address("osRtxInfo.thread.idle");
        m_delayed = address("osRtxInfo.thread.delay_list");
        m_waiting = address("osRtxInfo.thread.wait_list");
        m_timer = address("osRtxInfo.timer.thread");
        m_usable &= m_version && m_kernel && m_tick && m_current && m_ready && m_idle && m_delayed && m_waiting;
    }

    bool usable() const { return m_usable; }
    std::string name() const override { return "RTX5"; }
    std::string settings() const override { return "RTX_Config.h"; }
    std::optional<Variable> current() const override { return m_program.find("osRtxInfo.thread.run.curr"); }

    void clear() override
    {
        reset();
        m_known.clear();
    }

    void expect(const std::vector<uint32_t> &ids) override
    {
        for (const uint32_t id : ids)
            if (isMemory(id) && m_known.size() < kMaxTasks)
                m_known.try_emplace(id);
    }

    void addWords(std::vector<uint32_t> &words) const override
    {
        words.insert(words.end(), {m_version, m_kernel & ~3u, m_tick, m_current, m_ready, m_idle, m_delayed, m_waiting});
        if (m_timer)
            words.push_back(m_timer);
        for (const auto &[at, thread] : m_known) {
            for (const uint32_t offset : {0u, m_name, m_next, m_previous, m_delayNext, m_delayPrevious, m_join, m_delay, m_priority, m_flags, m_stack, m_size, m_top})
                words.push_back(at + offset);
            if (thread.object) {
                words.insert(words.end(), {thread.object, thread.object + 4});
                if (m_owner)
                    words.push_back(thread.object + m_owner);
            }
            addScan(thread.use, words);
        }
        addTexts(words);
    }

    void update(const Snapshot &s) override
    {
        const auto version = word(s, m_version), tick = word(s, m_tick), current = word(s, m_current);
        const auto state = byte(s, m_kernel);
        if (!version || !tick || !current || !state)
            return;
        updateTexts(s);
        // These are there from the start, and in no other program.
        const std::string odd = *version / 10000000 != 5 ? "its version would be " + std::to_string(*version)
                              : *state > 4 ? "its state would be " + std::to_string(*state)
                              : *state >= 2 && !isMemory(*current) && *current ? "the running thread is none" : "";
        m_odd = odd.empty() ? 0 : std::min(m_odd + 1, kSure);
        if (!odd.empty()) {
            if (m_odd == kSure) {
                m_doubt = odd;
                m_known.clear();
                m_tasks.clear();
                m_hints.clear();
                m_complete = false;
            }
            return;
        }
        m_doubt.clear();
        m_started = *state >= 2; // running, locked or suspended
        m_ticks = *tick;
        if (!m_started) {
            m_known.clear();
            m_tasks.clear();
            m_complete = false;
            return;
        }

        // Through the lists, as far as they are known.
        bool closed = true;
        std::map<uint32_t, uint32_t> left;
        uint32_t sum = 0, last = 0;
        const auto follow = [&](std::optional<uint32_t> at, uint32_t next, bool delays) {
            std::set<uint32_t> seen;
            while (at && isMemory(*at) && seen.insert(*at).second && m_known.size() < kMaxTasks) {
                const bool isNew = m_known.try_emplace(*at).second;
                if (isNew || !word(s, *at + next)) { // for the next round
                    closed = false;
                    return;
                }
                if (delays)
                    last = *at;
                if (byte(s, *at) != kThreadId)
                    return;
                if (delays && !left.contains(*at))
                    left[*at] = sum += word(s, *at + m_delay).value_or(0); // each is counted from the one before
                at = word(s, *at + next);
            }
        };
        follow(*current, m_next, false);
        follow(word(s, m_ready), m_next, false);
        follow(word(s, m_delayed), m_delayNext, true);
        // One may have ended while the list was read. What came after it still says so, and with none
        // before it, it has become the first.
        for (size_t i = 0; closed && i < m_known.size(); i++) {
            const auto rest = [&](uint32_t before) {
                return std::find_if(m_known.begin(), m_known.end(), [&](const auto &k) {
                    const auto at = k.first;
                    return !left.contains(at) && at != *current && byte(s, at) == kThreadId && (byte(s, at + 1).value_or(0) & 0xF) == 3
                        && byte(s, at + 1) != 3 && word(s, at + m_delay).value_or(kForever) != kForever && word(s, at + m_delayPrevious) == before;
                });
            };
            auto next = last ? rest(last) : m_known.end();
            if (next == m_known.end())
                next = rest(0);
            if (next == m_known.end())
                break;
            follow(next->first, m_delayNext, true);
        }
        follow(word(s, m_waiting), m_delayNext, false);
        for (const uint32_t one : {m_idle, m_timer})
            if (const auto at = one ? word(s, one) : std::nullopt; at && isMemory(*at) && m_known.try_emplace(*at).second)
                closed = false;

        m_tasks.clear();
        bool named = true, settled = true;
        const uint32_t idle = word(s, m_idle).value_or(0);
        for (auto &[at, thread] : m_known) {
            const auto head = word(s, at);
            if (!head) {
                closed = false;
                continue;
            }
            if ((*head & 0xFF) != kThreadId || !(*head >> 8 & 0xF)) { // it has ended, or there is none yet
                const unsigned missing = thread.missing + 1;
                thread = {};
                thread.missing = missing;
                continue;
            }
            thread.missing = 0;
            RtosTask task;
            const auto l = left.find(at);
            named &= describe(s, at, thread, uint8_t(*head >> 8), at == *current, task);
            // The list changes while it is read, and what comes after such a place is not found then.
            // It still wakes when it was going to.
            if (task.state != State::Blocked || word(s, at + m_delay) == kForever)
                thread.wakes.reset();
            else if (l != left.end())
                thread.wakes = *tick + l->second;
            if (thread.wakes && *thread.wakes - *tick < 0x80000000)
                task.ticksLeft = *thread.wakes - *tick;
            task.idle = at == idle;
            settled &= thread.use.settled();
            m_tasks.push_back(std::move(task)); // in order, as the map is
        }
        std::erase_if(m_known, [](const auto &k) { return k.second.missing >= kForgotten; });
        m_total = uint32_t(m_tasks.size());
        m_complete = closed && named && !m_tasks.empty();
        if (m_complete) // finding all of them goes first
            for (auto &[at, thread] : m_known)
                thread.use.plan(stackShare(m_tasks.size()));
        m_hints.clear();
        if (m_complete && settled && !m_filled)
            m_hints.push_back("OS_STACK_WATERMARK 1, which shows the most stack each thread ever used");
    }

private:
    struct Thread {
        uint32_t object = 0; // that it waits for
        unsigned missing = 0;
        std::optional<uint32_t> wakes; // at this tick
        StackUse use;
    };

    // Threads that wait for the same thing are in a list, and the first one leads to it.
    std::optional<uint32_t> waitsFor(const Snapshot &s, uint32_t at) const
    {
        for (size_t i = 0; i < kMaxTasks; i++) {
            const auto before = word(s, at + m_previous);
            if (!before || !isMemory(*before))
                return std::nullopt;
            if (!m_known.contains(*before))
                return *before;
            at = *before;
        }
        return std::nullopt;
    }

    // Returns false while some names are still to be read.
    bool describe(const Snapshot &s, uint32_t at, Thread &thread, uint8_t state, bool current, RtosTask &t)
    {
        const auto get = [&](uint32_t offset) { return word(s, at + offset).value_or(0); };
        const auto hex = [](const char *format, uint32_t v) {
            char text[24];
            std::snprintf(text, sizeof text, format, v);
            return std::string(text);
        };
        const uint32_t priorities = get(m_priority);
        t.id = at;
        t.saved = {SavedContext::Order::Rtx, at + m_top, at + m_priority + 2};
        t.priority = uint8_t(priorities);
        t.basePriority = uint8_t(priorities >> 8);
        const auto name = nameFrom(get(m_name));
        bool known = name.has_value();
        // The kernel lets threads go without one.
        t.name = !name ? "" : !name->empty() ? *name : "thread at " + hex("0x%08x", at);

        const uint8_t kind = state >> 4;
        t.state = current ? State::Running : (state & 0xF) == 3 ? State::Blocked : (state & 0xF) == 4 ? State::Deleted
                : (state & 0xF) == 1 || (state & 0xF) == 2 ? State::Ready : State::Suspended;
        uint32_t object = 0;
        if (t.state == State::Blocked) {
            static constexpr const char *kinds[] = {"", "delay", "the end of", "thread flags", "event flags", "mutex", "semaphore", "memory pool", "data in queue", "space in queue"};
            t.waitingFor = kind < std::size(kinds) ? kinds[kind] : "something";
            if (kind == 0) { // osThreadSuspend()
                t.state = State::Suspended;
            } else if (kind == 2) {
                for (const auto &[other, unused] : m_known)
                    if (word(s, other + m_join) == at)
                        t.waitingFor += " " + nameFrom(word(s, other + m_name).value_or(0)).value_or("a thread");
            } else if (kind == 3) {
                t.waitingFor += hex(" (0x%x)", get(m_flags));
            } else if (kind >= 4) {
                object = waitsFor(s, at).value_or(0);
                const auto id = object && object == thread.object ? byte(s, object) : std::nullopt;
                const auto pointer = id && *id > kThreadId && *id <= kLastId ? word(s, object + 4) : std::nullopt;
                const auto called = pointer ? nameFrom(*pointer) : std::nullopt;
                known &= called.has_value();
                t.waitingFor += " " + (called && !called->empty() ? *called : hex("at 0x%08x", object));
                if (kind == 4)
                    t.waitingFor += hex(" (0x%x)", get(m_flags));
                if (const auto holder = kind == 5 && m_owner && id ? word(s, object + m_owner) : std::nullopt; holder && m_known.contains(*holder))
                    if (const auto by = nameFrom(word(s, *holder + m_name).value_or(0)); by && !by->empty())
                        t.waitingFor += ", held by " + *by;
            }
        }
        thread.object = object;

        const uint32_t stack = get(m_stack), size = get(m_size), top = get(m_top), end = stack + size;
        if (isMemory(stack) && size > 8 && size < 1 << 24) {
            t.stackSize = size;
            const bool inside = top > stack && top < end;
            if (thread.use.stack != stack + 4 && inside)
                thread.use.begin(stack + 4, top);
            if (!current && inside)
                t.stackUsed = end - top;
            if (thread.use.stack == stack + 4) {
                m_filled |= thread.use.look(s, kFill);
                if (m_filled && thread.use.settled())
                    t.stackPeak = end - thread.use.used;
            }
        }
        return known;
    }

    bool m_usable = false;
    uint32_t m_name = 0, m_next = 0, m_previous = 0, m_delayNext = 0, m_delayPrevious = 0, m_join = 0, m_delay = 0, m_priority = 0, m_flags = 0, m_stack = 0, m_size = 0, m_top = 0; // in a thread
    uint32_t m_owner = 0; // in a mutex
    uint32_t m_version = 0, m_kernel = 0, m_tick = 0, m_current = 0, m_ready = 0, m_idle = 0, m_delayed = 0, m_waiting = 0, m_timer = 0;
    std::map<uint32_t, Thread> m_known;
};

} // namespace

std::unique_ptr<Rtos> findRtx(const Program &program)
{
    if (!program.kernelTypes.contains("osRtxThread_s"))
        return nullptr;
    auto rtos = std::make_unique<Rtx>(program);
    return rtos->usable() ? std::move(rtos) : nullptr;
}

} // namespace probe
