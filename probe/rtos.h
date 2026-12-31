// The tasks of whatever RTOS the target runs.
#pragma once
#include "probe/saved_context.h"
#include "probe/values.h"
#include "probe/variables.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace probe {

struct RtosTask {
    enum class State { Running, Ready, Blocked, Suspended, Deleted };
    uint32_t id = 0; // address of its control block, or 0 for a kernel that idles without a task
    SavedContext saved;      // where its registers are while it does not run
    std::string name;
    std::optional<uint32_t> number; // counts up with every task created
    std::optional<uint32_t> runTime; // that it had the core, in units of the program's own; wraps
    State state = State::Ready;
    bool idle = false; // runs when there is nothing to do
    int32_t priority = 0, basePriority = 0; // they differ while it has inherited one
    std::string waitingFor;                  // empty if it does not wait
    std::optional<uint32_t> ticksLeft;       // until it stops waiting
    std::optional<uint32_t> stackSize;       // bytes
    std::optional<uint32_t> stackUsed;       // when it last stopped running
    std::optional<uint32_t> stackPeak;       // the most it ever used
};

// Knows one kernel. Works in rounds: read the words it asks for, then hand them over. It
// never needs all of them to be from the same moment, so the core can keep running.
class Rtos {
public:
    virtual ~Rtos() = default;
    virtual std::string name() const = 0;
    virtual std::string settings() const { return "FreeRTOSConfig.h"; } // where hints() are to be followed
    virtual bool lowIsUrgent() const { return false; } // whether priority 0 goes before 1
    virtual void addWords(std::vector<uint32_t> &words) const = 0;
    virtual void update(const Snapshot &snapshot) = 0;
    // Forgets what it has found, for instance because the target was reset.
    virtual void clear() = 0;
    // Tasks that were there when the core halted, by `id`. The kernel may have been moving one
    // of them from one list to another just then, and nothing leads to it. For after clear().
    virtual void expect(const std::vector<uint32_t> &ids) = 0;

    // Holds the running task's `id`, or 0 if none runs. Nothing if there are several cores, with one each.
    virtual std::optional<Variable> current() const = 0;
    // The same for each core in turn. Empty if that is not known.
    virtual std::vector<Variable> currents() const
    {
        const auto one = current();
        return one ? std::vector{*one} : std::vector<Variable>();
    }

    const std::vector<RtosTask> &tasks() const { return m_tasks; }
    bool started() const { return m_started; }  // whether the scheduler runs
    bool complete() const { return m_complete; } // whether these are all the tasks
    uint32_t count() const { return m_total; }   // how many there are, by the kernel's own count
    uint32_t ticks() const { return m_ticks; }
    // Why what is in the kernel's variables cannot be right. Empty if it can. Then the rest means nothing.
    const std::string &doubt() const { return m_doubt; }
    // What to change in the program to see more.
    const std::vector<std::string> &hints() const { return m_hints; }

protected:
    std::vector<RtosTask> m_tasks; // in order of `id`
    std::vector<std::string> m_hints;
    std::string m_doubt;
    bool m_started = false, m_complete = false;
    uint32_t m_ticks = 0, m_total = 0;
};

// Null if the program has no kernel that is known here. `program` must outlive the result.
std::unique_ptr<Rtos> findRtos(const Program &program);
// The name of a kernel that the ELF contains, going by its symbols alone. Without the
// kernel's debug information, findRtos() cannot make sense of its tasks.
std::string rtosInSymbols(const std::string &elfPath);
std::unique_ptr<Rtos> findFreeRtos(const Program &program);
std::unique_ptr<Rtos> findThreadX(const Program &program);
std::unique_ptr<Rtos> findRtx(const Program &program);
std::unique_ptr<Rtos> findZephyr(const Program &program);

} // namespace probe
