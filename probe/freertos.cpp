// FreeRTOS keeps no list of all tasks, only lists of those in the same state. But each task's
// control block says which list it is in and what it waits for, so that a task needs just its
// own block to be described. Its neighbours in the lists lead to the other tasks.
#include "probe/rtos.h"
#include "probe/rtos_reader.h"
#include "probe/stack_use.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <tuple>

namespace probe {
namespace {

using State = RtosTask::State;
constexpr uint32_t kFill = 0xA5A5A5A5;
constexpr size_t kMaxTasks = 256, kMaxHandles = 512;
constexpr uint32_t kStackWords = 96;    // read per round to check how much was ever used
constexpr uint32_t kMostTasks = 1000;
constexpr unsigned kSure = 3, kEmpty = 10; // rounds that make no sense, until that is said
constexpr unsigned kMissing = 2;        // rounds until a task that makes no sense is no longer shown
constexpr unsigned kForgotten = 5;      // and until it is forgotten: a new one often gets the same memory

class FreeRtos final : public Rtos {
public:
    explicit FreeRtos(const Program &program) : m_program(program)
    {
        const int tcb = program.kernelTypes.at("tskTaskControlBlock");
        const auto top = field(tcb, "pxTopOfStack"), state = field(tcb, "xStateListItem"),
                   event = field(tcb, "xEventListItem"), priority = field(tcb, "uxPriority"),
                   stack = field(tcb, "pxStack"), name = field(tcb, "pcTaskName");
        const auto lists = program.node("pxReadyTasksLists");
        if (!top || !state || !event || !priority || !stack || !name || !lists)
            return;
        const auto next = field(state->type, "pxNext"), previous = field(state->type, "pxPrevious"),
                   owner = field(state->type, "pvOwner"),
                   wake = field(state->type, "xItemValue");
        auto container = field(state->type, "pxContainer");
        if (!container) // configENABLE_BACKWARD_COMPATIBILITY renames it, and is on by default
            container = field(state->type, "pvContainer");
        const TypeInfo &ready = type(lists->type);
        const auto end = field(ready.element, "xListEnd");
        if (!next || !previous || !owner || !container || !wake || !end || ready.kind != TypeInfo::Kind::Array)
            return;
        m_top = top->offset;
        m_state = state->offset;
        m_event = event->offset;
        m_priority = priority->offset;
        m_stack = stack->offset;
        m_name = name->offset;
        m_nameSize = std::min(64u, type(name->type).size);
        m_next = next->offset;
        m_previous = previous->offset;
        m_owner = owner->offset;
        m_container = container->offset;
        m_wake = wake->offset;
        m_tickSize = std::min(4u, type(wake->type).size); // 2 with configUSE_16_BIT_TICKS
        if (m_tickSize != 2 && m_tickSize != 4)
            return;
        m_itemSize = type(state->type).size;
        m_end = end->offset;
        m_listSize = type(ready.element).size;
        m_base = field(tcb, "uxBasePriority");
        m_stackEnd = field(tcb, "pxEndOfStack");
        m_notify = field(tcb, "ucNotifyState");
        m_number = field(tcb, "uxTCBNumber");        // with configUSE_TRACE_FACILITY
        m_runTime = field(tcb, "ulRunTimeCounter"); // with configGENERATE_RUN_TIME_STATS

        m_priorities = ready.count;
        for (uint32_t i = 0; i < ready.count; i++)
            m_lists[lists->address + i * m_listSize] = Kind::Ready;
        for (const auto &[variable, kind] : {std::pair("xDelayedTaskList1", Kind::Delayed), {"xDelayedTaskList2", Kind::Delayed},
                                             {"xPendingReadyList", Kind::Pending}, {"xSuspendedTaskList", Kind::Suspended},
                                             {"xTasksWaitingTermination", Kind::Deleted}})
            if (const auto n = program.node(variable))
                m_lists[n->address] = kind;
        m_count = address("uxCurrentNumberOfTasks");
        m_tick = address("xTickCount");
        m_running = address("xSchedulerRunning");
        m_delayedNow = address("pxDelayedTaskList");
        if (const auto idle = program.node("xIdleTaskHandles")) // one per core
            for (uint32_t i = 0; i < program.childCount(*idle); i++)
                m_idle.push_back(program.child(*idle, i).address);
        else if (const uint32_t handle = address("xIdleTaskHandle")) // before V11
            m_idle.push_back(handle);
        if (const auto one = program.node("pxCurrentTCB")) {
            m_current = {one->address};
        } else if (const auto many = program.node("pxCurrentTCBs")) { // several cores
            for (uint32_t i = 0; i < program.childCount(*many); i++)
                m_current.push_back(program.child(*many, i).address);
        }

        if (const auto q = program.kernelTypes.find("QueueDefinition"); q != program.kernelTypes.end()) {
            const auto send = field(q->second, "xTasksWaitingToSend"), receive = field(q->second, "xTasksWaitingToReceive"),
                       head = field(q->second, "pcHead"), waiting = field(q->second, "uxMessagesWaiting"),
                       length = field(q->second, "uxLength"), item = field(q->second, "uxItemSize"), u = field(q->second, "u");
            if (send && receive && head && waiting && length && item) {
                m_queue = {send->offset, receive->offset, head->offset, waiting->offset, length->offset, item->offset,
                           std::nullopt, std::nullopt, std::nullopt, type(q->second).size};
                if (const auto kind = field(q->second, "ucQueueType")) // these two as well
                    m_queue->type = kind->offset;
                if (const auto number = field(q->second, "uxQueueNumber"))
                    m_queue->number = number->offset;
                if (u)
                    if (const auto semaphore = field(u->type, "xSemaphore"))
                        if (const auto holder = field(semaphore->type, "xMutexHolder"))
                            m_queue->holder = u->offset + semaphore->offset + holder->offset;
            }
        }
        if (const auto g = program.kernelTypes.find("EventGroupDef_t"); g != program.kernelTypes.end())
            if (const auto list = field(g->second, "xTasksWaitingForBits"))
                m_group = list->offset;
        if (const auto p = program.kernelTypes.find("MemPoolDef_t"); p != program.kernelTypes.end()) // of CMSIS-RTOS2
            if (const auto semaphore = field(p->second, "sem"))
                m_poolSemaphore = semaphore->offset;
        for (const Node &n : program.variables)
            if (n.path != "xQueueRegistry") // of the kernel itself
                findHandles(n, 0);
        std::stable_partition(m_handles.begin(), m_handles.end(), [](const Handle &h) { return h.pointer; }); // the better names
        // The names that the program gave to vQueueAddToRegistry().
        if (const auto registry = program.node("xQueueRegistry"))
            for (uint32_t i = 0; i < program.childCount(*registry); i++) {
                const Node entry = program.child(*registry, i);
                const auto called = field(entry.type, "pcQueueName"), handle = field(entry.type, "xHandle");
                if (called && handle)
                    m_registry.push_back({entry.address + handle->offset, entry.address + called->offset});
            }
        m_usable = m_count && m_tick && m_running && !m_current.empty();
    }

    // Peripherals must be left alone, whatever a stray pointer says.
    bool isMemory(uint32_t a) const { return !(a & 3) && a >= 0x400 && mayBeMemory(a, m_program.espressif); }

    bool usable() const { return m_usable; }
    std::string name() const override { return "FreeRTOS"; }

    std::optional<Variable> current() const override
    {
        return m_current.size() == 1 ? m_program.find("pxCurrentTCB") : std::nullopt;
    }
    std::vector<Variable> currents() const override
    {
        if (const auto one = current())
            return {*one};
        std::vector<Variable> all;
        for (size_t i = 0; i < m_current.size(); i++)
            if (const auto v = m_program.find("pxCurrentTCBs[" + std::to_string(i) + "]"))
                all.push_back(*v);
        return all;
    }

    void clear() override
    {
        m_known.clear();
        m_objects.clear();
        m_texts.clear();
        m_tasks.clear();
        m_started = m_complete = m_filled = false;
        m_doubt.clear();
        m_odd = m_empty = 0;
    }

    void expect(const std::vector<uint32_t> &ids) override
    {
        m_ticks = 0; // these count from another time
        for (const uint32_t tcb : ids)
            if (isMemory(tcb) && m_known.size() < kMaxTasks)
                m_known.try_emplace(tcb).first->second.expected = true;
    }

    void addWords(std::vector<uint32_t> &words) const override
    {
        for (const uint32_t a : {m_count, m_tick, m_running, m_delayedNow})
            if (a)
                words.push_back(a & ~3u); // a short one may be in the middle
        words.insert(words.end(), m_current.begin(), m_current.end());
        words.insert(words.end(), m_idle.begin(), m_idle.end());
        for (const auto &[list, kind] : m_lists)
            for (const uint32_t link : {m_next, m_previous})
                words.push_back(list + m_end + link);
        for (const auto &[tcb, task] : m_known) {
            words.push_back(tcb + m_top);
            range(tcb + m_state, m_itemSize, words);
            range(tcb + m_event, m_itemSize, words);
            words.push_back(tcb + m_priority);
            words.push_back(tcb + m_stack);
            range(tcb + m_name, m_nameSize, words);
            if (m_base)
                words.push_back(tcb + m_base->offset);
            if (m_stackEnd)
                words.push_back(tcb + m_stackEnd->offset);
            for (const auto &extra : {m_number, m_runTime})
                if (extra)
                    words.push_back(tcb + extra->offset);
            if (m_notify)
                range(tcb + m_notify->offset, type(m_notify->type).size, words);
            for (const auto &[from, count] : task.scan)
                range(from, 4 * count, words);
        }
        bool unnamed = false;
        for (const auto &[list, object] : m_objects) {
            if (object.settled) {
                if (object.holder)
                    words.push_back(object.holder);
                continue;
            }
            unnamed |= !object.looked;
            if (m_queue)
                for (const uint32_t offset : {m_queue->send, m_queue->receive})
                    if (isMemory(list - offset))
                        range(list - offset, m_queue->size, words);
            words.push_back(list + m_end + m_wake);
        }
        if (unnamed) {
            for (const auto &h : m_handles) {
                if (h.pointer)
                    words.push_back(h.address);
                if (h.inPool)
                    words.push_back(h.inPool);
            }
            for (const auto &[handle, name] : m_registry) {
                words.push_back(handle);
                words.push_back(name);
            }
            for (const auto &[at, text] : m_texts)
                if (!text)
                    range(at, kNameSize, words);
        }
    }

    void update(const Snapshot &s) override
    {
        const auto count = word(s, m_count), tick = ticksAt(s, m_tick), running = word(s, m_running);
        if (!count || !tick || !running)
            return;
        m_started = *running != 0;
        const bool wrapped = m_ticks > longest() / 4 * 3 && *tick < longest() / 4; // with 16 bits that is about once a minute
        if (!m_started || (*tick < m_ticks / 2 && !wrapped)) { // reset, or not there yet
            const auto kept = std::tuple(m_odd, m_empty, m_doubt); // as numbers without sense also do that
            clear();
            std::tie(m_odd, m_empty, m_doubt) = kept;
            m_started = *running != 0;
        }
        m_ticks = *tick;
        m_total = *count;
        // In a program that is not the one of the ELF, these variables hold something else.
        const std::string odd = *running > 1 ? "xSchedulerRunning is " + std::to_string(*running) + ", and not 0 or 1"
                              : m_started && (*count == 0 || *count > kMostTasks) ? "it counts " + std::to_string(*count) + " tasks" : "";
        m_odd = odd.empty() ? 0 : std::min(m_odd + 1, kSure);
        if (m_odd == kSure) { // and not just while it starts
            m_doubt = odd;
            m_known.clear();
            m_objects.clear();
            m_tasks.clear();
            m_hints.clear();
            m_complete = false;
            return;
        }
        if (odd.empty())
            m_doubt.clear();
        if (!m_started)
            return;

        std::set<uint32_t> found, current;
        const auto link = [&](std::optional<uint32_t> item) { // leads to a task, or the end of a list
            if (item && isMemory(*item) && isMemory(*item - m_state) && !isEnd(*item))
                found.insert(*item - m_state);
        };
        for (const uint32_t a : m_current)
            if (const auto tcb = word(s, a); tcb && isMemory(*tcb)) {
                current.insert(*tcb);
                found.insert(*tcb);
            }
        for (const auto &[list, kind] : m_lists)
            for (const uint32_t offset : {m_next, m_previous})
                link(word(s, list + m_end + offset));

        // If a task that is known is in no list and the kernel counts one more than there are in
        // them, the kernel is just moving it. It stays like that if the core halts then.
        size_t listed = 0;
        for (const auto &[tcb, task] : m_known)
            listed += word(s, tcb + m_state + m_owner) == tcb &&
                      (current.contains(tcb) || m_lists.contains(word(s, tcb + m_state + m_container).value_or(0)));
        size_t moving = *count > listed ? *count - listed : 0;

        for (auto it = m_known.begin(); it != m_known.end();) {
            auto &[tcb, task] = *it;
            const auto top = word(s, tcb + m_top);
            if (!top) { // only just discovered, or it cannot be read
                it = gone(task) ? m_known.erase(it) : std::next(it);
                continue;
            }
            // One that is just being created looks the same, in memory that another may have had.
            const bool moves = moving && !current.contains(tcb) && word(s, tcb + m_state + m_container) == 0u &&
                               (task.expected || (!task.info.name.empty() && task.info.name == nameOf(s, tcb)));
            if (describe(s, tcb, task, current.contains(tcb), moves, *top)) {
                moving -= moves;
                task.missing = 0;
                task.shown = true;
                link(word(s, tcb + m_state + m_next));
                link(word(s, tcb + m_state + m_previous));
            } else if (gone(task)) {
                it = m_known.erase(it);
                continue;
            }
            ++it;
        }
        for (const uint32_t tcb : found)
            if (m_known.size() < kMaxTasks)
                m_known.try_emplace(tcb);

        nameObjects(s);
        planStacks();
        m_tasks.clear();
        for (const auto &[tcb, task] : m_known)
            if (task.shown)
                m_tasks.push_back(task.info);
        m_empty = m_tasks.empty() ? std::min(m_empty + 1, kEmpty) : 0;
        m_doubt = m_empty == kEmpty ? "it counts " + std::to_string(*count) + (*count == 1 ? " task" : " tasks") + ", but nothing leads to one" : "";
        m_complete = m_tasks.size() >= *count; // one that is gone may still be here for a moment
        m_hints.clear();
        const auto unknown = [&](auto member) {
            return std::any_of(m_tasks.begin(), m_tasks.end(), [&](const RtosTask &t) { return !(t.*member); });
        };
        const bool settled = std::all_of(m_known.begin(), m_known.end(), [](const auto &t) { return t.second.settled(); });
        if (!m_tasks.empty() && !m_filled && settled)
            m_hints.push_back("configCHECK_FOR_STACK_OVERFLOW 2 shows the most stack each task ever used");
        if (!m_stackEnd && unknown(&RtosTask::stackSize)) // else it is only of a task that comes or goes right now
            m_hints.push_back("configRECORD_STACK_HIGH_ADDRESS 1 shows the size of every stack");
        if (!m_number)
            m_hints.push_back("configUSE_TRACE_FACILITY 1 numbers the tasks and tells the kinds of semaphore apart");
    }

private:
    enum class Kind { Ready, Delayed, Pending, Suspended, Deleted };
    struct Task : StackUse {
        RtosTask info;
        bool shown = false, expected = false;
        unsigned missing = 0;
    };
    struct Object { // what a list of waiting tasks belongs to
        std::string text, held;
        bool looked = false; // for its name
        std::string name;
        bool pool = false; // the name is that of a memory pool
        bool settled = false; // only the holder can still change
        uint32_t holder = 0;  // address of that, for a mutex
    };
    struct Handle {
        uint32_t address;
        bool pointer; // to the object, which is otherwise at `address` itself
        std::string path;
        bool pool = false;   // a memory pool, whose tasks wait for a semaphore in it
        uint32_t inPool = 0; // where the pointer to that is, once known
    };
    struct Queue {
        uint32_t send, receive, head, waiting, length, item;
        std::optional<uint32_t> holder, type, number;
        uint32_t size;
    };

    const TypeInfo &type(int id) const { return m_program.types[size_t(id)]; }
    std::optional<TypeInfo::Member> field(int id, const char *name) const
    {
        for (const auto &m : type(id).members)
            if (m.name == name)
                return m;
        return std::nullopt;
    }
    uint32_t address(const char *variable) const
    {
        const auto n = m_program.node(variable);
        return n ? n->address : 0;
    }
    static void range(uint32_t from, uint32_t size, std::vector<uint32_t> &words)
    {
        for (uint32_t a = from & ~3u; a < from + size; a += 4)
            words.push_back(a);
    }
    static std::optional<uint32_t> word(const Snapshot &s, uint32_t a)
    {
        uint32_t v = 0;
        if (!a || s.read(a, 4, reinterpret_cast<uint8_t *>(&v)) != Snapshot::Result::Ok)
            return std::nullopt;
        return v;
    }
    // A TickType_t.
    std::optional<uint32_t> ticksAt(const Snapshot &s, uint32_t a) const
    {
        uint32_t v = 0;
        if (!a || s.read(a, m_tickSize, reinterpret_cast<uint8_t *>(&v)) != Snapshot::Result::Ok)
            return std::nullopt;
        return v;
    }
    uint32_t longest() const { return m_tickSize == 2 ? 0xFFFF : 0xFFFFFFFF; } // portMAX_DELAY
    bool isEnd(uint32_t item) const { return m_lists.contains(item - m_end); }

    // Variables that may name a queue or the like, by the types that FreeRTOS gives them.
    void findHandles(const Node &n, int depth)
    {
        const TypeInfo &t = type(n.type);
        if (m_handles.size() >= kMaxHandles)
            return;
        for (const char *name : {"QueueHandle_t", "SemaphoreHandle_t", "EventGroupHandle_t",
                                 "osMessageQueueId_t", "osSemaphoreId_t", "osMutexId_t", "osEventFlagsId_t", // CMSIS-RTOS2
                                 "osMessageQId", "osSemaphoreId", "osMutexId"})                              // and before
            if (t.name == name)
                m_handles.push_back({n.address, true, n.path});
        if (m_poolSemaphore && t.name == "osMemoryPoolId_t")
            m_handles.push_back({n.address, true, n.path, true});
        for (const char *name : {"StaticQueue_t", "StaticSemaphore_t", "StaticEventGroup_t"})
            if (t.name == name) {
                m_handles.push_back({n.address, false, n.path});
                return;
            }
        const uint32_t count = m_program.childCount(n);
        if (depth < 4 && (t.kind == TypeInfo::Kind::Struct || count <= 64))
            for (uint32_t i = 0; i < count; i++)
                findHandles(m_program.child(n, i), depth + 1);
    }

    static bool gone(Task &task)
    {
        task.missing++;
        task.shown = task.shown && task.missing < kMissing;
        return task.missing >= kForgotten;
    }

    std::string nameOf(const Snapshot &s, uint32_t tcb) const
    {
        char text[65] = {};
        s.read(tcb + m_name, m_nameSize, reinterpret_cast<uint8_t *>(text));
        std::string name = text;
        for (char &c : name)
            if (uint8_t(c) < 0x20)
                c = '?';
        return name;
    }

    // Returns false if this does not look like a task. `moves`: it is in no list.
    bool describe(const Snapshot &s, uint32_t tcb, Task &task, bool current, bool moves, uint32_t top)
    {
        const auto owner = word(s, tcb + m_state + m_owner), owner2 = word(s, tcb + m_event + m_owner),
                   priority = word(s, tcb + m_priority), list = word(s, tcb + m_state + m_container),
                   event = word(s, tcb + m_event + m_container), wake = ticksAt(s, tcb + m_state + m_wake),
                   stack = word(s, tcb + m_stack);
        if (owner != tcb || owner2 != tcb || !priority || *priority >= m_priorities || !list || !event || !wake || !stack ||
            !isMemory(top) || !isMemory(*stack) || top < *stack)
            return false;
        const auto kind = m_lists.find(*list);
        const bool pending = m_lists.contains(*event);
        if (kind == m_lists.end() && !current && !moves)
            return false;

        RtosTask &t = task.info;
        auto number = m_number ? word(s, tcb + m_number->offset) : std::nullopt;
        if (number == 0u) // they start at 1, so it was read while the task was being created
            number.reset();
        if (number != t.number) { // another task, in the memory of one that is gone
            t = {};
            task.stack = 0;
            task.scan.clear();
        }
        t.number = number;
        t.runTime = m_runTime ? word(s, tcb + m_runTime->offset) : std::nullopt;
        t.id = tcb;
        t.name = nameOf(s, tcb);
        t.idle = std::any_of(m_idle.begin(), m_idle.end(), [&](uint32_t a) { return word(s, a) == tcb; });
        t.saved = {m_program.espressif ? SavedContext::Order::Espressif : m_program.riscv ? SavedContext::Order::Riscv : SavedContext::Order::Stack, tcb + m_top};
        t.priority = *priority;
        t.basePriority = m_base ? word(s, tcb + m_base->offset).value_or(*priority) : *priority;
        bool notify = false;
        if (m_notify) {
            uint8_t states[32] = {};
            const uint32_t n = std::min<uint32_t>(sizeof states, type(m_notify->type).size);
            s.read(tcb + m_notify->offset, n, states);
            notify = std::find(states, states + n, 1) != states + n; // taskWAITING_NOTIFICATION
        }

        t.waitingFor.clear();
        t.ticksLeft.reset();
        const bool waits = kind != m_lists.end() && (kind->second == Kind::Delayed || kind->second == Kind::Suspended) && !pending;
        if (current) {
            t.state = State::Running;
        } else if (moves) {
            t.state = State::Ready; // or about to be, as only a running task can start to wait
        } else if (!waits) {
            t.state = kind->second == Kind::Deleted ? State::Deleted : State::Ready;
        } else {
            const bool forever = kind->second == Kind::Suspended;
            t.state = forever && !*event && !notify ? State::Suspended : State::Blocked;
            if (*event)
                t.waitingFor = m_objects[*event].text; // may still be empty
            else if (notify)
                t.waitingFor = "notification";
            else if (!forever)
                t.waitingFor = "delay";
            if (!forever) {
                // In the other list, the time comes after the tick count has wrapped.
                const auto now = m_delayedNow ? word(s, m_delayedNow) : std::optional(*list);
                const uint32_t left = (*wake - m_ticks) & longest();
                t.ticksLeft = now == *list && *wake < m_ticks ? 0 : left;
            }
        }

        if (task.stack != *stack) {
            task.begin(*stack, top);
            t.stackSize = declaredSize(*stack);
        }
        if (m_stackEnd && !t.stackSize) // points to the last word, or the one before it if that is better aligned
            if (const auto end = word(s, tcb + m_stackEnd->offset); end && *end > *stack && *end - *stack < 1 << 24)
                t.stackSize = (*end + 4 - *stack + 7) & ~7u;
        t.stackUsed.reset();
        if (t.stackSize && !current && top <= *stack + *t.stackSize)
            t.stackUsed = *stack + *t.stackSize - top;
        scanStack(s, task);
        return true;
    }

    // The size of the array that starts at `stack`, if there is one.
    std::optional<uint32_t> declaredSize(uint32_t stack) const
    {
        for (const Node &root : m_program.variables) {
            Node n = root;
            for (;;) {
                const TypeInfo &t = type(n.type);
                if (stack < n.address || stack - n.address >= t.size)
                    break;
                if (t.kind == TypeInfo::Kind::Array) {
                    const TypeInfo &e = type(t.element);
                    if (e.kind == TypeInfo::Kind::Scalar)
                        return n.address == stack ? std::optional(t.size) : std::nullopt;
                    if (!e.size)
                        break;
                    n = m_program.child(n, (stack - n.address) / e.size);
                } else if (t.kind == TypeInfo::Kind::Struct) {
                    std::optional<Node> inner;
                    for (uint32_t i = 0; i < m_program.childCount(n) && !inner; i++)
                        if (Node c = m_program.child(n, i); stack >= c.address && stack - c.address < type(c.type).size)
                            inner = std::move(c);
                    if (!inner)
                        break;
                    n = std::move(*inner);
                } else {
                    break;
                }
            }
        }
        return std::nullopt;
    }

    void scanStack(const Snapshot &s, Task &task)
    {
        m_filled |= task.look(s, kFill);
        task.info.stackPeak.reset();
        if (m_filled && task.settled() && task.info.stackSize)
            task.info.stackPeak = task.stack + *task.info.stackSize - task.used;
    }

    // Shares out what may be read of the stacks in the next round.
    void planStacks()
    {
        const uint32_t each = std::max<uint32_t>(4, kStackWords / uint32_t(std::max<size_t>(1, m_known.size())));
        for (auto &[tcb, task] : m_known) {
            if (!task.shown || task.used <= task.stack)
                continue;
            task.plan(each);
        }
    }

    void nameObjects(const Snapshot &s)
    {
        std::set<uint32_t> used;
        for (const auto &[tcb, task] : m_known)
            if (const auto event = word(s, tcb + m_event + m_container);
                event && *event && isMemory(*event) && !m_lists.contains(*event))
                used.insert(*event);
        std::erase_if(m_objects, [&](const auto &o) { return !used.contains(o.first); });
        for (const uint32_t list : used) {
            const auto [it, isNew] = m_objects.try_emplace(list);
            Object &object = it->second;
            if (object.settled) {
                addHolder(s, object);
            } else if (!isNew && word(s, list + m_end + m_wake)) { // or else it is read in the next round
                describeObject(s, list, object);
                object.settled = object.looked;
                addHolder(s, object);
            }
        }
        // Tasks were described before their objects were.
        for (auto &[tcb, task] : m_known)
            if (const auto event = word(s, tcb + m_event + m_container); event && m_objects.contains(*event))
                if (task.info.state == State::Blocked)
                    task.info.waitingFor = m_objects[*event].text + m_objects[*event].held;
    }

    void addHolder(const Snapshot &s, Object &object) const
    {
        object.held.clear();
        if (const auto t = m_known.find(word(s, object.holder).value_or(0)); t != m_known.end() && t->second.shown)
            object.held = ", held by " + t->second.info.name;
    }

    void describeObject(const Snapshot &s, uint32_t list, Object &object)
    {
        const auto ending = [&](uint32_t l) { return ticksAt(s, l + m_end + m_wake) == longest(); };
        const auto called = [&](uint32_t base, const char *what) {
            if (!object.looked) {
                object.looked = true;
                for (auto &h : m_handles) {
                    auto value = h.pointer ? word(s, h.address) : h.address;
                    if (h.pool && value) {
                        h.inPool = isMemory(*value) ? *value + *m_poolSemaphore : 0;
                        value = h.inPool ? word(s, h.inPool) : 0;
                    }
                    if (!value)
                        object.looked = false; // not read yet
                    else if ((*value & ~1u) == base) { // CMSIS-RTOS2 marks recursive mutexes with that bit
                        object.name = h.path;
                        object.pool = h.pool;
                        break;
                    }
                }
                if (object.name.empty())
                    for (const auto &[handle, name] : m_registry) {
                        const auto value = word(s, handle), at = word(s, name);
                        if (!value || !at) {
                            object.looked = false;
                        } else if (*value == base && isMemory(*at & ~3u)) {
                            auto &text = m_texts.try_emplace(*at).first->second;
                            if (!text)
                                text = textAt(s, *at);
                            object.looked &= text.has_value();
                            object.name = text.value_or("");
                            break;
                        }
                    }
                object.looked |= !object.name.empty();
            }
            if (object.pool)
                return "a block of " + object.name;
            if (!object.name.empty())
                return std::string(what) + " " + object.name;
            char text[40];
            std::snprintf(text, sizeof text, "%s at 0x%08x", what, base);
            return std::string(text);
        };
        if (m_queue)
            for (const bool sending : {true, false}) {
                const uint32_t q = list - (sending ? m_queue->send : m_queue->receive);
                const auto waiting = word(s, q + m_queue->waiting), length = word(s, q + m_queue->length),
                           item = word(s, q + m_queue->item), head = word(s, q + m_queue->head);
                if (!waiting || !length || !item || !head || !*length || *waiting > *length + 1 ||
                    !ending(q + m_queue->send) || !ending(q + m_queue->receive))
                    continue;
                uint8_t kind = 0;
                if (m_queue->type && s.read(q + *m_queue->type, 1, &kind) != Snapshot::Result::Ok)
                    continue;
                static const char *const semaphores[] = {"semaphore", "mutex", "counting semaphore", "binary semaphore", "recursive mutex"};
                if (kind == 5) { // queueQUEUE_TYPE_SET
                    object.text = called(q, "queue set");
                } else if (*item) {
                    object.text = called(q, sending ? "space in queue" : "data in queue");
                } else if (*head) {
                    object.text = called(q, kind < 5 ? semaphores[kind] : "semaphore");
                } else {
                    object.text = called(q, kind == 4 ? "recursive mutex" : "mutex");
                    object.holder = m_queue->holder ? q + *m_queue->holder : 0;
                }
                // The program can number its queues for tracing, which helps with one that has no name.
                if (const auto n = m_queue->number ? word(s, q + *m_queue->number) : std::nullopt; n && *n && object.name.empty())
                    object.text += " (number " + std::to_string(*n) + ")";
                return;
            }
        if (m_group && ending(list)) {
            object.text = called(list - *m_group, "event group");
            return;
        }
        object.looked = true;
        object.text = "something unknown";
    }

    const Program &m_program;
    bool m_usable = false, m_filled = false;
    uint32_t m_top = 0, m_state = 0, m_event = 0, m_priority = 0, m_stack = 0, m_name = 0, m_nameSize = 0; // in a task
    uint32_t m_next = 0, m_previous = 0, m_owner = 0, m_container = 0, m_wake = 0, m_itemSize = 0, m_tickSize = 4; // in a list item
    unsigned m_odd = 0, m_empty = 0; // rounds in a row without any sense, and without any task
    uint32_t m_end = 0, m_listSize = 0;                                                                   // in a list
    std::optional<TypeInfo::Member> m_base, m_stackEnd, m_notify, m_number, m_runTime;
    uint32_t m_priorities = 0, m_count = 0, m_tick = 0, m_running = 0, m_delayedNow = 0;
    std::vector<uint32_t> m_current, m_idle; // addresses of the pointers
    std::map<uint32_t, Kind> m_lists;
    std::optional<Queue> m_queue;
    std::optional<uint32_t> m_group;
    std::optional<uint32_t> m_poolSemaphore;
    std::vector<Handle> m_handles;
    std::vector<std::pair<uint32_t, uint32_t>> m_registry; // addresses of a handle and of the pointer to its name
    std::map<uint32_t, std::optional<std::string>> m_texts; // the names, by where they are
    std::map<uint32_t, Task> m_known;
    std::map<uint32_t, Object> m_objects; // by the address of the list
};

} // namespace

std::unique_ptr<Rtos> findFreeRtos(const Program &program)
{
    if (!program.kernelTypes.contains("tskTaskControlBlock"))
        return nullptr;
    auto rtos = std::make_unique<FreeRtos>(program);
    return rtos->usable() ? std::move(rtos) : nullptr;
}

} // namespace probe
