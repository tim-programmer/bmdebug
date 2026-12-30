// ThreadX keeps all threads in one ring. Queues and the like have names of their own, and each
// thread points to the one that it waits for. There is no idle thread: with nothing to do, the
// kernel waits inside its PendSV handler, and no thread is the current one.
#include "probe/rtos.h"
#include "probe/stack_use.h"

#include <cstring>
#include <map>
#include <set>
#include <tuple>
#include <utility>

namespace probe {
namespace {

using State = RtosTask::State;
constexpr uint32_t kFill = 0xEFEFEFEF, kThreadId = 0x54485244; // "THRD"
constexpr uint32_t kInitializing = 0xF0F0F0F0; // _tx_thread_system_state until the first thread runs
constexpr uint32_t kTimerSlots = 32;           // TX_TIMER_ENTRIES
constexpr uint32_t kMostThreads = 1000;
constexpr size_t kMaxThreads = 256;
constexpr uint32_t kStackWords = 96; // read per round to check how much was ever used
constexpr uint32_t kNameSize = 32;
constexpr unsigned kForgotten = 30;  // rounds until a thread that is gone is forgotten
constexpr unsigned kSure = 3;        // rounds that make no sense, until that is said

bool isMemory(uint32_t a) { return !(a & 3) && ((a >= 0x400 && a < 0x40000000) || (a >= 0x60000000 && a < 0xA0000000)); }

class ThreadX final : public Rtos {
public:
    explicit ThreadX(const Program &program) : m_program(program)
    {
        const int thread = program.kernelTypes.at("TX_THREAD_STRUCT");
        const auto offset = [&](int in, const std::string &name) -> uint32_t {
            const auto f = field(in, name);
            m_usable &= f.has_value();
            return f ? f->offset : 0;
        };
        m_usable = true;
        m_id = offset(thread, "tx_thread_id");
        m_top = offset(thread, "tx_thread_stack_ptr");
        m_stack = offset(thread, "tx_thread_stack_start");
        m_runs = offset(thread, "tx_thread_run_count");
        m_size = offset(thread, "tx_thread_stack_size");
        m_name = offset(thread, "tx_thread_name");
        m_priority = offset(thread, "tx_thread_priority");
        m_state = offset(thread, "tx_thread_state");
        m_object = offset(thread, "tx_thread_suspend_control_block");
        m_info = offset(thread, "tx_thread_suspend_info");
        m_next = offset(thread, "tx_thread_created_next");
        if (const auto user = field(thread, "tx_thread_user_priority"))
            m_base = user->offset;
        if (const auto timer = field(thread, "tx_thread_timer")) {
            const auto left = field(timer->type, "tx_timer_internal_remaining_ticks"), slot = field(timer->type, "tx_timer_internal_list_head");
            if (left && slot) {
                m_left = timer->offset + left->offset;
                m_slot = timer->offset + slot->offset;
            }
        }
        const auto address = [&](const char *variable) {
            const auto n = program.node(variable);
            return n ? n->address : 0;
        };
        m_first = address("_tx_thread_created_ptr");
        m_count = address("_tx_thread_created_count");
        m_clock = address("_tx_timer_system_clock");
        m_system = address("_tx_thread_system_state");
        m_timer = address("_tx_timer_current_ptr");
        const auto current = program.find("_tx_thread_current_ptr"); // an array if there are several cores
        m_current = current ? current->address : 0;
        m_usable &= m_first && m_count && m_clock && m_system && m_current;

        for (const auto &[state, type, prefix, what] : {std::tuple(5u, "TX_QUEUE_STRUCT", "tx_queue", "queue"),
                                                       {6u, "TX_SEMAPHORE_STRUCT", "tx_semaphore", "semaphore"},
                                                       {7u, "TX_EVENT_FLAGS_GROUP_STRUCT", "tx_event_flags_group", "event flags"},
                                                       {8u, "TX_BLOCK_POOL_STRUCT", "tx_block_pool", "a block of"},
                                                       {9u, "TX_BYTE_POOL_STRUCT", "tx_byte_pool", "memory of"},
                                                       {13u, "TX_MUTEX_STRUCT", "tx_mutex", "mutex"}}) {
            Object o{what, {}, {}};
            if (const auto t = program.kernelTypes.find(type); t != program.kernelTypes.end()) {
                if (const auto name = field(t->second, std::string(prefix) + "_name"))
                    o.name = name->offset;
                if (const auto more = field(t->second, state == 5 ? "tx_queue_enqueued" : "tx_mutex_owner"))
                    o.more = more->offset;
            }
            m_objects[state] = o;
        }
    }

    bool usable() const { return m_usable; }
    std::string name() const override { return "ThreadX"; }
    std::string settings() const override { return "tx_user.h"; }
    bool lowIsUrgent() const override { return true; }
    std::optional<Variable> current() const override { return m_program.find("_tx_thread_current_ptr"); }

    void clear() override
    {
        m_known.clear();
        m_texts.clear();
        m_tasks.clear();
        m_hints.clear();
        m_doubt.clear();
        m_started = m_complete = m_filled = false;
        m_odd = 0;
    }

    void expect(const std::vector<uint32_t> &ids) override
    {
        for (const uint32_t id : ids) // saves the rounds to find them
            if (isMemory(id) && m_known.size() < kMaxThreads)
                m_known.try_emplace(id);
    }

    void addWords(std::vector<uint32_t> &words) const override
    {
        words.insert(words.end(), {m_first, m_count, m_clock, m_system, m_current});
        if (m_timer)
            words.push_back(m_timer);
        for (const auto &[at, thread] : m_known) {
            for (const uint32_t offset : {m_id, m_runs, m_top, m_stack, m_size, m_name, m_priority, m_state, m_object, m_info, m_next})
                words.push_back(at + offset);
            if (m_base)
                words.push_back(at + *m_base);
            if (m_slot) {
                words.push_back(at + m_left);
                words.push_back(at + m_slot);
            }
            if (const auto o = m_objects.find(thread.state); o != m_objects.end() && isMemory(thread.object))
                for (const auto &offset : {o->second.name, o->second.more})
                    if (offset)
                        words.push_back(thread.object + *offset);
            for (const auto &[from, count] : thread.use.scan)
                for (uint32_t i = 0; i < count; i++)
                    words.push_back(from + 4 * i);
        }
        for (const auto &[at, text] : m_texts)
            if (!text)
                for (uint32_t a = at & ~3u; a < at + kNameSize; a += 4)
                    words.push_back(a);
    }

    void update(const Snapshot &s) override
    {
        const auto first = word(s, m_first), count = word(s, m_count), clock = word(s, m_clock), system = word(s, m_system), current = word(s, m_current);
        if (!first || !count || !clock || !system || !current)
            return;
        m_started = *count > 0 && *system < kInitializing;
        m_ticks = *clock;
        for (auto &[at, text] : m_texts)
            if (!text)
                text = textAt(s, at);
        if (!m_started) {
            m_known.clear();
            m_tasks.clear();
            m_complete = false;
            m_doubt.clear();
            m_odd = 0;
            return;
        }
        m_total = *count + 1; // with the idle one

        // In a program that is not the one of the ELF, these variables hold something else.
        const auto mark = m_known.contains(*first) ? word(s, *first + m_id) : std::nullopt;
        const std::string odd = *count > kMostThreads ? "it counts " + std::to_string(*count) + " threads"
                              : !isMemory(*first) ? "its list of threads does not lead to one"
                              : mark && *mark != kThreadId ? "what should be its first thread is none" : "";
        m_odd = odd.empty() ? 0 : std::min(m_odd + 1, kSure);
        if (m_odd == kSure) {
            m_doubt = odd;
            m_known.clear();
            m_tasks.clear();
            m_hints.clear();
            m_complete = false;
            if (isMemory(*first))
                m_known.try_emplace(*first); // to see when it is one again
            return;
        }
        if (!odd.empty() || (!m_doubt.empty() && !mark))
            return;
        m_doubt.clear();

        // Around the ring, as far as it is known.
        std::vector<uint32_t> ring;
        std::set<uint32_t> seen;
        bool closed = false;
        for (uint32_t at = *first; ring.size() < kMaxThreads;) {
            if (!seen.insert(at).second) {
                closed = at == *first;
                break;
            }
            const auto next = m_known.contains(at) ? word(s, at + m_next) : std::nullopt;
            if (!next) {
                m_known.try_emplace(at); // for the next round
                break;
            }
            // One that is just being created or deleted. What is read together is still some
            // milliseconds apart, and what a deleted one led to stays in there.
            const bool there = word(s, at + m_id) == kThreadId;
            if (there)
                ring.push_back(at);
            if (!isMemory(*next) || (!there && !m_known.contains(*next)))
                break;
            at = *next;
        }

        m_tasks.clear();
        RtosTask idle;
        idle.name = "(idle)";
        idle.idle = true;
        idle.state = *current ? State::Ready : State::Running;
        idle.priority = idle.basePriority = kIdlePriority;
        m_tasks.push_back(idle);
        bool named = true, settled = true;
        for (const uint32_t at : ring) {
            Thread &thread = m_known[at];
            RtosTask task;
            named &= describe(s, at, thread, at == *current, task);
            settled &= thread.use.settled();
            m_tasks.push_back(std::move(task));
        }
        std::sort(m_tasks.begin(), m_tasks.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
        for (const uint32_t at : ring)
            m_known[at].missing = 0;
        if (closed) // The others are gone, but a new one often gets the same memory.
            std::erase_if(m_known, [&](auto &k) {
                auto &[at, thread] = k;
                if (std::find(ring.begin(), ring.end(), at) != ring.end())
                    return false;
                const unsigned missing = thread.missing + 1;
                thread = {};
                thread.missing = missing;
                return missing >= kForgotten;
            });
        m_complete = closed && named;
        const uint32_t each = std::max<uint32_t>(4, kStackWords / uint32_t(std::max<size_t>(1, ring.size())));
        for (const uint32_t at : ring)
            m_known[at].use.plan(each);
        m_hints.clear();
        if (m_complete && settled && !m_filled)
            m_hints.push_back("no TX_DISABLE_STACK_FILLING, which shows the most stack each thread ever used");
    }

private:
    static constexpr uint32_t kIdlePriority = 1024; // just below the lowest that there can be
    struct Object {
        const char *what;
        std::optional<uint32_t> name, more; // where these are in it
    };
    struct Thread {
        uint32_t state = 0, object = 0, runs = 0;
        unsigned missing = 0;
        StackUse use;
    };

    std::optional<TypeInfo::Member> field(int id, const std::string &name) const
    {
        for (const auto &m : m_program.types[size_t(id)].members)
            if (m.name == name)
                return m;
        return std::nullopt;
    }
    static std::optional<uint32_t> word(const Snapshot &s, uint32_t a)
    {
        uint32_t v = 0;
        if (!a || s.read(a, 4, reinterpret_cast<uint8_t *>(&v)) != Snapshot::Result::Ok)
            return std::nullopt;
        return v;
    }

    // Nothing until it was read.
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
    // Asks for it if it is new.
    std::optional<std::string> nameFrom(uint32_t at)
    {
        if (at < 0x400 || (at >= 0x40000000 && at < 0x60000000) || at >= 0xA0000000)
            return std::string();
        return m_texts.try_emplace(at).first->second;
    }

    // Returns false while some names are still to be read.
    bool describe(const Snapshot &s, uint32_t at, Thread &thread, bool current, RtosTask &t)
    {
        const auto get = [&](uint32_t offset) { return word(s, at + offset).value_or(0); };
        bool known = true;
        t.id = at;
        t.savedStack = at + m_top;
        const auto name = nameFrom(get(m_name));
        known &= name.has_value();
        t.name = name.value_or("");
        t.priority = get(m_priority);
        t.basePriority = m_base ? get(*m_base) : t.priority;

        const uint32_t state = get(m_state), object = get(m_object);
        const bool same = state == thread.state && object == thread.object; // or what it waits for was not read yet
        thread.state = state;
        thread.object = object;
        t.state = current ? State::Running : state == 0 ? State::Ready : state <= 2 ? State::Deleted : state == 3 ? State::Suspended : State::Blocked;
        if (t.state == State::Blocked) {
            if (state == 4) {
                t.waitingFor = "delay";
            } else if (const auto o = m_objects.find(state); o != m_objects.end()) {
                t.waitingFor = o->second.what;
                const auto pointer = same && o->second.name ? word(s, object + *o->second.name) : std::nullopt;
                const auto called = pointer ? nameFrom(*pointer) : std::nullopt;
                known &= called.has_value() || !isMemory(object) || !o->second.name;
                const auto more = same && o->second.more ? word(s, object + *o->second.more) : std::nullopt;
                if (state == 5 && more)
                    t.waitingFor = *more ? "space in queue" : "data in queue";
                char number[20];
                std::snprintf(number, sizeof number, "0x%08x", object);
                t.waitingFor += " " + (called && !called->empty() ? *called : std::string("at ") + number);
                if (state == 7) {
                    std::snprintf(number, sizeof number, " (0x%x)", get(m_info));
                    t.waitingFor += number;
                }
                if (state == 13 && more && m_known.contains(*more))
                    if (const auto holder = nameFrom(word(s, *more + m_name).value_or(0)); holder && !holder->empty())
                        t.waitingFor += ", held by " + *holder;
            } else {
                t.waitingFor = state == 11 ? "file" : state == 12 ? "network" : state == 14 ? "a change of priority" : "a driver";
            }
            // Timers are in 32 lists, one for each of the next ticks. What is left beyond that is in the timer.
            const auto slot = m_slot ? word(s, at + m_slot) : std::nullopt, now = m_timer ? word(s, m_timer) : std::nullopt;
            if (slot && *slot && now && !((*slot - *now) & 3)) {
                const uint32_t left = get(m_left), away = ((*slot - *now) / 4 & (kTimerSlots - 1)) + 1;
                // Further away than it ever was: these were not read at the same moment, and it is just over.
                t.ticksLeft = left > kTimerSlots ? away + left - kTimerSlots : left && away > left ? 0 : away;
            }
        }

        const uint32_t runs = get(m_runs); // counts up from 0
        if (std::exchange(thread.runs, runs) > runs)
            thread.use = {};
        const uint32_t stack = (get(m_stack) + 3) & ~3u, size = get(m_size), top = get(m_top);
        if (isMemory(stack) && size && size < 1 << 24) {
            t.stackSize = size;
            const uint32_t end = get(m_stack) + size;
            const bool inside = top >= stack && top < end;
            if (thread.use.stack != stack && inside)
                thread.use.begin(stack, top);
            if (!current && inside)
                t.stackUsed = end - top;
            if (thread.use.stack == stack) {
                m_filled |= thread.use.look(s, kFill);
                if (m_filled && thread.use.settled())
                    t.stackPeak = end - thread.use.used;
            }
        }
        return known;
    }

    const Program &m_program;
    bool m_usable = false, m_filled = false;
    unsigned m_odd = 0;
    uint32_t m_id = 0, m_runs = 0, m_top = 0, m_stack = 0, m_size = 0, m_name = 0, m_priority = 0, m_state = 0, m_object = 0, m_info = 0, m_next = 0, m_left = 0, m_slot = 0; // in a thread
    std::optional<uint32_t> m_base;
    uint32_t m_first = 0, m_count = 0, m_clock = 0, m_system = 0, m_timer = 0, m_current = 0;
    std::map<uint32_t, Object> m_objects; // by the state of a thread that waits for one
    std::map<uint32_t, Thread> m_known;
    std::map<uint32_t, std::optional<std::string>> m_texts;
};

} // namespace

std::unique_ptr<Rtos> findThreadX(const Program &program)
{
    if (!program.kernelTypes.contains("TX_THREAD_STRUCT"))
        return nullptr;
    auto rtos = std::make_unique<ThreadX>(program);
    return rtos->usable() ? std::move(rtos) : nullptr;
}

} // namespace probe
