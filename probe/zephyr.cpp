// Zephyr. With CONFIG_THREAD_MONITOR the kernel has a list of all threads. Most programs go without,
// but nearly all threads are global variables, so those are found by their type. In the same way, what
// a thread waits for is called by the variable that it is in.
#include "probe/rtos_reader.h"

#include <algorithm>
#include <cstdio>
#include <set>
#include <tuple>

namespace probe {
namespace {

using State = RtosTask::State;
constexpr uint32_t kFill = 0xAAAAAAAA;
enum : uint8_t { kPending = 1 << 1, kSleeping = 1 << 2, kDead = 1 << 3, kSuspended = 1 << 4 }; // thread_state

class Zephyr final : public RtosReader {
public:
    explicit Zephyr(const Program &program) : RtosReader(program), m_thread(program.kernelTypes.at("k_thread"))
    {
        m_usable = true;
        const auto need = [&](std::string_view path) {
            const auto f = inside(m_thread, path);
            m_usable &= f.has_value();
            return f ? f->first : 0;
        };
        const auto maybe = [&](std::string_view path) {
            const auto f = inside(m_thread, path);
            return f ? std::optional(f->first) : std::nullopt;
        };
        m_pendedOn = need("base.pended_on");
        m_state = need("base.thread_state");
        m_priority = need("base.prio");
        m_registers = need("callee_saved.v1");
        m_top = need("callee_saved.psp");
        m_switched = maybe("switch_handle").has_value();
        m_high = maybe("arch.preempt_float");
        m_return = maybe("arch.mode_exc_return");
        m_next = maybe("next_thread");
        m_held = maybe("held_mutexes");
        m_original = maybe("orig_prio");
        m_events = maybe("events");
        m_stack = maybe("stack_info.start");
        m_size = maybe("stack_info.size");
        if (const auto name = inside(m_thread, "name"); name && program.types[size_t(name->second)].kind == TypeInfo::Kind::Array) {
            m_name = name->first;
            m_nameSize = std::min(program.types[size_t(name->second)].size, kNameSize);
        }
        // With another backend for its timeouts than a list, there is no ticks left.
        if (const auto node = maybe("base.timeout.node"), ticks = maybe("base.timeout.dticks"); node && ticks) {
            m_timeout = *node;
            m_delta = *ticks - *node;
            m_timeouts = address("timeout_list");
        }

        m_current = address("_kernel.cpus[0].current");
        m_idle = address("_kernel.cpus[0].idle_thread");
        m_list = m_next ? address("_kernel.threads") : 0;
        m_several = program.node("_kernel.cpus[1]").has_value();
        m_tick = address("curr_tick");
        m_usable &= m_current && m_idle;
        size_t left = 4096;
        for (const Node &v : program.variables)
            findThreads(v.type, v.address, v.path, left);
        m_idleThread = address("z_idle_threads[0]");
        reset();
    }

    bool usable() const { return m_usable; }
    std::string name() const override { return "Zephyr"; }
    std::string settings() const override { return "prj.conf"; }
    bool lowIsUrgent() const override { return true; }
    std::optional<Variable> current() const override { return m_several ? std::nullopt : m_program.find("_kernel.cpus[0].current"); }

    void clear() override
    {
        reset();
        m_known.clear();
        m_nodes.clear();
    }

    void expect(const std::vector<uint32_t> &ids) override
    {
        for (const uint32_t id : ids)
            if (isMemory(id) && m_known.size() < kMaxTasks)
                m_known.try_emplace(id);
    }

    void addWords(std::vector<uint32_t> &words) const override
    {
        words.insert(words.end(), {m_current, m_idle});
        for (const uint32_t a : {m_list, m_tick, m_timeouts})
            if (a)
                words.push_back(a);
        for (const auto &[at, thread] : m_known) {
            for (const uint32_t offset : {m_pendedOn, m_state & ~3u, m_priority & ~3u, m_top})
                words.push_back(at + offset);
            for (const auto &offset : {m_next, m_held, m_original, m_events, m_stack, m_size})
                if (offset)
                    words.push_back(at + (*offset & ~3u));
            for (uint32_t i = 0; m_name && i < m_nameSize; i += 4)
                words.push_back(at + *m_name + i);
            for (const auto &a : thread.object.more)
                if (a)
                    words.push_back(a);
            addScan(thread.use, words);
        }
        for (const auto &[at, missing] : m_nodes)
            words.insert(words.end(), {at, at + 4, at + m_delta});
    }

    void update(const Snapshot &s) override
    {
        const auto current = word(s, m_current), idle = word(s, m_idle);
        if (!current || !idle)
            return;
        // The kernel sets these up before anything else, and one of them never changes.
        const std::string odd = *current && !isMemory(*current) ? "the running thread is none"
                              : *idle && (m_idleThread ? *idle != m_idleThread : !isMemory(*idle)) ? "its idle thread is another variable" : "";
        m_odd = odd.empty() ? 0 : std::min(m_odd + 1, kSure);
        if (!odd.empty()) {
            if (m_odd == kSure) {
                m_doubt = odd;
                m_known.clear();
                m_nodes.clear();
                m_tasks.clear();
                m_hints.clear();
                m_complete = false;
            }
            return;
        }
        m_doubt.clear();
        m_started = *current && *idle;
        m_ticks = word(s, m_tick).value_or(0);
        if (!m_started) {
            m_known.clear();
            m_nodes.clear();
            m_tasks.clear();
            m_complete = false;
            return;
        }

        bool closed = true;
        const auto know = [&](uint32_t at) {
            if (isMemory(at) && m_known.size() < kMaxTasks && m_known.try_emplace(at).second)
                closed = false;
        };
        know(*current);
        know(*idle);
        // Also with the list, which is quicker to follow with most of the threads known.
        if (!m_list || m_tasks.empty())
            for (const auto &[at, name] : m_globals)
                know(at);
        std::set<uint32_t> listed;
        if (m_list) {
            auto at = word(s, m_list);
            closed &= at.has_value();
            while (at && isMemory(*at) && listed.insert(*at).second && m_known.size() < kMaxTasks) {
                know(*at);
                at = word(s, *at + *m_next);
                closed &= at.has_value();
            }
        }
        const auto left = timeouts(s);

        m_tasks.clear();
        bool settled = true;
        for (auto &[at, thread] : m_known) {
            const auto state = byte(s, at + m_state);
            const auto top = word(s, at + m_top), stack = m_stack ? word(s, at + *m_stack) : std::nullopt;
            if (!state || !top) {
                closed = false;
                continue;
            }
            // One that is not in the list was deleted, unless the list was just being changed. And a
            // global one that was not created yet has no stack.
            const bool there = at == *current || at == *idle || (m_list ? listed.contains(at) && !(*state & kDead) : isMemory(*top & ~3u) && (!stack || *stack));
            if (!there) {
                const unsigned missing = thread.missing + 1;
                thread = {};
                thread.missing = missing;
                continue;
            }
            thread.missing = 0;
            RtosTask task;
            closed &= describe(s, at, thread, *state, at == *current, left, task);
            task.idle = at == *idle;
            settled &= thread.use.settled();
            m_tasks.push_back(std::move(task));
        }
        for (auto &task : m_tasks) // now that all have names
            if (const uint32_t holder = m_known[task.id].holder)
                for (const auto &other : m_tasks)
                    if (other.id == holder)
                        task.waitingFor += ", held by " + other.name;
        if (m_list)
            std::erase_if(m_known, [](const auto &k) { return k.second.missing >= kForgotten; });
        if (m_timeouts) // read those of all threads from now on, rather than find them one by one
            for (const auto &[at, thread] : m_known)
                if (!thread.missing)
                    m_nodes.try_emplace(at + m_timeout);
        m_total = uint32_t(m_tasks.size());
        m_complete = closed;
        if (m_complete) // finding all of them goes first
            for (auto &[at, thread] : m_known)
                thread.use.plan(stackShare(m_tasks.size()));
        m_hints.clear();
        if (!m_list)
            m_hints.push_back("CONFIG_THREAD_MONITOR=y, which also shows threads that are not global variables");
        if (!m_name)
            m_hints.push_back("CONFIG_THREAD_NAME=y, for the names of threads");
        if (m_complete && settled && !m_filled)
            m_hints.push_back("CONFIG_INIT_STACKS=y, which shows the most stack each thread ever used");
    }

private:
    // What a thread waits for.
    struct Object {
        uint32_t queue = 0;   // the wait queue in it
        std::string kind, name;
        uint32_t more[2] = {}; // what else to read: a mutex's owner, or how many messages there are and can be
    };
    struct Thread {
        unsigned missing = 0;
        std::optional<uint32_t> wakes; // at this tick
        uint32_t doubtful = 0;         // or at this one, if that is seen again
        Object object;
        uint32_t holder = 0; // of the mutex that it waits for
        StackUse use;
    };

    // Offset and type of "base.timeout" and such.
    std::optional<std::pair<uint32_t, int>> inside(int type, std::string_view path) const
    {
        uint32_t offset = 0;
        while (!path.empty()) {
            const size_t dot = std::min(path.find('.'), path.size());
            const auto f = field(type, std::string(path.substr(0, dot)));
            if (!f)
                return std::nullopt;
            offset += f->offset;
            type = f->type;
            path.remove_prefix(std::min(dot + 1, path.size()));
        }
        return std::pair(offset, type);
    }

    void findThreads(int type, uint32_t at, const std::string &path, size_t &left)
    {
        const TypeInfo &t = m_program.types[size_t(type)];
        if (t.name == m_program.types[size_t(m_thread)].name) {
            if (left && m_globals.size() < kMaxTasks)
                m_globals.emplace(at, readable(path));
            return;
        }
        if (!left || t.size < m_program.types[size_t(m_thread)].size)
            return;
        left--;
        if (t.kind == TypeInfo::Kind::Struct)
            for (const auto &m : t.members)
                findThreads(m.type, at + m.offset, path + "." + m.name, left);
        else if (t.kind == TypeInfo::Kind::Array && t.count)
            for (uint32_t i = 0; i < t.count && left; i++)
                findThreads(t.element, at + i * (t.size / t.count), path + "[" + std::to_string(i) + "]", left);
    }
    // K_THREAD_DEFINE() and the kernel itself put more around the names of variables.
    static std::string readable(std::string path)
    {
        if (path == "z_main_thread")
            return "main";
        if (path.starts_with("z_idle_threads["))
            return "idle";
        if (path.starts_with("_k_thread_obj_"))
            path.erase(0, 14);
        if (path.ends_with(".thread"))
            path.resize(path.size() - 7);
        return path;
    }

    // Finds the variable that holds this wait queue, and what kind of thing it is in.
    Object objectAt(uint32_t queue) const
    {
        static constexpr std::tuple<const char *, const char *, const char *, const char *> kinds[] = {
            {"k_sem", "semaphore", "", ""}, {"k_mutex", "mutex", "owner", ""}, {"k_msgq", "queue", "used_msgs", "max_msgs"},
            {"k_fifo", "data in fifo", "", ""}, {"k_lifo", "data in lifo", "", ""}, {"k_queue", "data in queue", "", ""}, {"k_event", "events", "", ""},
            {"k_condvar", "condition", "", ""}, {"k_mem_slab", "a block of", "", ""}, {"k_heap", "memory of", "", ""},
            {"k_stack", "data in stack", "", ""}, {"k_pipe", "pipe", "", ""}, {"k_mbox", "mailbox", "", ""}, {"k_thread", "the end of", "", ""},
            {"k_work_q", "work in", "", ""}, {"k_timer", "timer", "", ""}, {"k_futex", "futex", "", ""}};
        Object o;
        o.queue = queue;
        for (const Node &v : m_program.variables) {
            int type = v.type;
            uint32_t at = v.address;
            std::string path = v.path;
            if (queue < at || queue - at >= std::max(m_program.types[size_t(type)].size, 1u))
                continue;
            if (path.ends_with("k_poll::wait_q")) {
                o.kind = "k_poll()";
                return o;
            }
            for (int depth = 0; depth < 16; depth++) {
                const TypeInfo &t = m_program.types[size_t(type)];
                for (const auto &[name, kind, first, second] : kinds)
                    if (t.name == name) {
                        o.kind = kind;
                        o.name = t.name == "k_thread" ? readable(path) : path;
                        size_t i = 0;
                        for (const char *member : {first, second})
                            if (const auto f = *member ? field(type, member) : std::nullopt)
                                o.more[i++] = at + f->offset;
                        return o;
                    }
                if (t.kind == TypeInfo::Kind::Array && t.count && t.size >= t.count) {
                    const uint32_t each = t.size / t.count, i = (queue - at) / each;
                    at += i * each;
                    path += "[" + std::to_string(i) + "]";
                    type = t.element;
                    continue;
                }
                const auto m = std::find_if(t.members.begin(), t.members.end(), [&](const auto &x) {
                    return queue >= at + x.offset && queue - at - x.offset < m_program.types[size_t(x.type)].size;
                });
                if (m == t.members.end())
                    break;
                at += m->offset;
                path += "." + m->name;
                type = m->type;
            }
            // Something of another kind, but that much is known.
            o.kind = "something in";
            o.name = v.path;
        }
        if (o.kind.empty()) {
            char text[20];
            std::snprintf(text, sizeof text, "0x%08x", queue);
            o.kind = "something at";
            o.name = text;
        }
        return o;
    }

    // Ticks until each of the kernel's timeouts, by address. Each is counted from the one before. The list
    // changes while it is read, so what is left over after a gap goes on by who was before it.
    std::map<uint32_t, uint32_t> timeouts(const Snapshot &s)
    {
        std::map<uint32_t, uint32_t> left;
        if (!m_timeouts)
            return left;
        uint32_t sum = 0;
        std::optional<uint32_t> at = word(s, m_timeouts);
        for (size_t i = 0; i < 2 * kMaxTasks; i++) {
            if (!at || !isMemory(*at) || *at == m_timeouts || left.contains(*at)) {
                const auto next = std::find_if(m_nodes.begin(), m_nodes.end(), [&](const auto &n) {
                    const auto before = left.contains(n.first) ? std::nullopt : word(s, n.first + 4);
                    return before && (*before == m_timeouts || left.contains(*before));
                });
                if (next == m_nodes.end())
                    break;
                at = next->first;
                const auto before = left.find(word(s, *at + 4).value_or(0));
                sum = before == left.end() ? 0 : before->second;
            }
            const auto delta = word(s, *at + m_delta);
            if (!delta) { // for the next round
                if (m_nodes.size() < 2 * kMaxTasks)
                    m_nodes.try_emplace(*at);
                break;
            }
            left[*at] = sum += *delta;
            m_nodes[*at] = 0;
            at = word(s, *at);
        }
        std::erase_if(m_nodes, [&](auto &n) { return !left.contains(n.first) && ++n.second >= kForgotten; });
        return left;
    }

    // The sum is wrong if the list changed meanwhile, but not twice in the same way.
    void noteWake(Thread &thread, uint32_t tick) const
    {
        const auto near = [&](uint32_t other) { return tick - other + 50 <= 100; };
        const bool passed = !thread.wakes || *thread.wakes - m_ticks - 1 >= 0x7FFFFFFF;
        if (passed || near(*thread.wakes) || near(thread.doubtful))
            thread.wakes = tick;
        thread.doubtful = tick;
    }

    // Returns false while something is still to be read.
    bool describe(const Snapshot &s, uint32_t at, Thread &thread, uint8_t state, bool current, const std::map<uint32_t, uint32_t> &left, RtosTask &t)
    {
        const auto get = [&](uint32_t offset) { return word(s, at + offset).value_or(0); };
        bool known = true;
        t.id = at;
        if (!m_switched)
            t.saved = {SavedContext::Order::Zephyr, at + m_top, m_return && m_high ? at + *m_return : 0, at + m_registers, m_high ? at + *m_high : 0};
        if (m_name) {
            char text[kNameSize + 1] = {};
            s.read(at + *m_name, m_nameSize, reinterpret_cast<uint8_t *>(text));
            for (char *c = text; *c; c++)
                t.name += uint8_t(*c) < 0x20 ? '?' : *c;
        }
        if (const auto global = m_globals.find(at); t.name.empty() && global != m_globals.end())
            t.name = global->second;
        if (t.name.empty()) {
            char text[32];
            std::snprintf(text, sizeof text, "thread at 0x%08x", at);
            t.name = text;
        }
        t.priority = t.basePriority = int8_t(byte(s, at + m_priority).value_or(0));
        if (m_original && m_held && get(*m_held)) // only then it is kept
            t.basePriority = int8_t(byte(s, at + *m_original).value_or(0));

        const auto waits = left.find(at + m_timeout);
        t.state = current ? State::Running : state & kDead ? State::Deleted : state & kPending ? State::Blocked
                // Older versions suspend a thread that sleeps.
                : state & (kSleeping | kSuspended) && waits != left.end() ? State::Blocked
                : state & kSleeping && thread.wakes ? State::Blocked
                : state & (kSleeping | kSuspended) ? State::Suspended : State::Ready;
        thread.holder = 0;
        if (t.state != State::Blocked)
            thread.wakes.reset();
        else if (waits != left.end())
            noteWake(thread, m_ticks + waits->second);
        if (thread.wakes && *thread.wakes - m_ticks < 0x80000000)
            t.ticksLeft = *thread.wakes - m_ticks;
        if (t.state == State::Blocked && !(state & kPending)) {
            t.waitingFor = "delay";
        } else if (t.state == State::Blocked) {
            const uint32_t queue = get(m_pendedOn);
            if (queue && queue != thread.object.queue) {
                thread.object = objectAt(queue);
                known &= !thread.object.more[0];
            }
            const Object &o = thread.object;
            const auto first = word(s, o.more[0]), second = word(s, o.more[1]);
            t.waitingFor = o.kind + (o.name.empty() ? "" : " " + o.name);
            if (o.kind == "queue" && first && second)
                t.waitingFor = (*first >= *second ? "space in " : "data in ") + t.waitingFor;
            if (o.kind == "events" && m_events) {
                char text[20];
                std::snprintf(text, sizeof text, " (0x%x)", get(*m_events));
                t.waitingFor += text;
            }
            thread.holder = o.kind == "mutex" ? first.value_or(0) : 0;
        }

        if (m_stack && m_size) {
            const uint32_t stack = (get(*m_stack) + 3) & ~3u, end = get(*m_stack) + get(*m_size), top = get(m_top);
            if (isMemory(stack) && end > stack + 8 && end - stack < 1 << 24) {
                t.stackSize = get(*m_size);
                const uint32_t lowest = stack + 4; // CONFIG_STACK_SENTINEL has its own mark in the first
                const bool here = top >= lowest && top < end;
                if (thread.use.stack != lowest && here)
                    thread.use.begin(lowest, top);
                if (!current && here)
                    t.stackUsed = end - top;
                if (thread.use.stack == lowest) {
                    m_filled |= thread.use.look(s, kFill);
                    if (m_filled && thread.use.settled())
                        t.stackPeak = end - thread.use.used;
                }
            }
        }
        return known;
    }

    const int m_thread; // the type
    bool m_usable = false, m_several = false, m_switched = false;
    uint32_t m_pendedOn = 0, m_state = 0, m_priority = 0, m_registers = 0, m_top = 0, m_timeout = 0; // in a thread
    std::optional<uint32_t> m_high, m_return, m_next, m_held, m_original, m_events, m_stack, m_size, m_name;
    uint32_t m_nameSize = 0;
    uint32_t m_delta = 0; // in a timeout
    uint32_t m_current = 0, m_idle = 0, m_list = 0, m_tick = 0, m_timeouts = 0, m_idleThread = 0;
    std::map<uint32_t, std::string> m_globals; // threads that are global variables
    std::map<uint32_t, Thread> m_known;
    std::map<uint32_t, unsigned> m_nodes; // timeouts, and for how many rounds they were not in the list
};

} // namespace

std::unique_ptr<Rtos> findZephyr(const Program &program)
{
    if (!program.kernelTypes.contains("k_thread"))
        return nullptr;
    auto rtos = std::make_unique<Zephyr>(program);
    return rtos->usable() ? std::move(rtos) : nullptr;
}

} // namespace probe
