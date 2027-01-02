#include "probe/live_sampler.h"
#include "probe/flash.h"
#include "probe/log.h"
#include "probe/pause.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>

namespace probe {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t CYCCNT = 0xE0001004, DWT_CTRL = 0xE0001000, DEMCR = 0xE000EDFC, CPUID = 0xE000ED00;
constexpr size_t kMaxRestartTimes = 200;
constexpr size_t kMaxQueued = 4'000'000; // doubles, so 32 MB

struct Mark {
    Clock::time_point host;
    uint32_t cycles;
    double took; // seconds
};

// Pairs a host time with a cycle count, using the quickest of several reads.
Mark mark(Memory &mem)
{
    Mark best{};
    auto shortest = Clock::duration::max();
    for (int i = 0; i < 20; i++) {
        const auto t0 = Clock::now();
        const uint32_t cycles = mem.read32(CYCCNT);
        const auto took = Clock::now() - t0;
        if (took < shortest) {
            shortest = took;
            best = {t0 + took / 2, cycles, std::chrono::duration<double>(took).count()};
        }
    }
    return best;
}

double rate(const Mark &a, const Mark &b)
{
    return double(b.cycles - a.cycles) / std::chrono::duration<double>(b.host - a.host).count();
}

// Returns the cycle counter's frequency, or 0 if it is missing or not steady. It can stop
// while the core sleeps, which would make it useless as a time base.
double measureClock(Memory &mem, RunControl &core, bool &sleeps, const std::function<void()> &meanwhile = {})
{
    sleeps = false;
    if (core.riscv() || std::getenv("BMDEBUG_NO_CYCLE_COUNTER")) // the former cannot be read while it runs, the latter is for testing
        return 0;
    if ((mem.read32(CPUID) >> 16 & 0xF) == 0xC) // ARMv6-M, such as Cortex-M0+: there is no such counter
        return 0;
    try {
        mem.write32(DEMCR, mem.read32(DEMCR) | 1u << 24);
        mem.write32(DWT_CTRL, mem.read32(DWT_CTRL) | 1u);
    } catch (const ReadOnly &e) { // it may be on already, and plots work without it too
        log(std::string("Not switching the cycle counter on: ") + e.what());
    }
    const Mark a = mark(mem);
    // Over a slow connection the marks are less exact, so put them further apart.
    const double wait1 = std::clamp(100 * a.took, 0.04, 0.5), wait2 = std::clamp(250 * a.took, 0.11, 1.0);
    int asleep = 0;
    constexpr int kLooks = 20;
    for (int i = 0; i < kLooks; i++) {
        // A GDB server does not say it. Otherwise the register is not for us to read, as that clears its note of a reset.
        asleep += mem.flashServer() ? (mem.read32(0xE000EDF0) >> 18 & 1) != 0 : core.state() == RunControl::State::Sleeping;
        pauseFor(std::chrono::microseconds(int64_t(wait1 / kLooks * 1e6)));
        if (meanwhile)
            meanwhile();
    }
    const Mark b = mark(mem);
    for (double left = wait2; left > 0; left -= 0.002) {
        pauseFor(std::chrono::microseconds(int64_t((meanwhile ? std::min(left, 0.002) : left) * 1e6)));
        if (!meanwhile)
            break;
        meanwhile();
    }
    const Mark c = mark(mem);
    const double first = rate(a, b), second = rate(b, c);
    const double tolerance = std::max(0.01, std::max({a.took, b.took, c.took}) * (1 / wait1 + 1 / wait2));
    if (first > 1e5 && std::abs(second / first - 1) < tolerance)
        return rate(a, c);
    sleeps = asleep > 0;
    char text[240];
    std::snprintf(text, sizeof text, "The cycle counter is not steady: %.2f MHz, then %.2f MHz (within %.1f%% would do). The core was asleep in %d of %d looks%s",
                  first / 1e6, second / 1e6, 100 * tolerance, asleep, kLooks, sleeps ? ", and the counter stands still then. The times of samples come from this computer's clock instead" : "");
    log(text);
    return 0;
}

} // namespace

// What goes on with SWO, on the thread.
struct LiveSampler::Swo {
    std::shared_ptr<const SwoConfig> config;
    SwoPort *port = nullptr; // null if it failed
    SwoSetup setup = {};
    SwoDecoder decoder = {};
    std::vector<SwoPort::Data> early = {}; // was fetched while there was no time for it
    double hz = 0; // of its time stamps
    unsigned resets = 0; // the chip's side is gone after one
    // The chip only tells the time between packets. A packet can't come before it was sent, so how the two clocks
    // relate is known from the quickest one lately.
    std::optional<double> offset = {};
    double best = 0, moved = 0; // what `offset` should be by now, and when it last went there
    bool doubtful = true; // time stamps may be missing
    double soonest = 1e9, since = 0, last = 0;
    uint64_t bytes = 0, overflows = 0, lost = 0;
    double nextChange = 0;
    std::vector<unsigned> watchpoints = {}; // for SwoConfig::traced

    void clearWatchpoints(RunControl &core)
    {
        const size_t n = std::exchange(watchpoints, {}).size();
        for (size_t i = 0; i < n; i++)
            core.clearWatchpoint(config->traced[i].address, config->traced[i].size, RunControl::Access::Trace);
    }

    static constexpr double kSmall = 1e-3; // later packets can well be some 0.1 ms quicker than all of the first ones

    double at(uint64_t cycles, double now)
    {
        last = std::min(now + kSmall, std::max(last, double(cycles) / hz + offset.value_or(now)));
        return last;
    }
    void arrived(double now)
    {
        const double could = now - double(decoder.cycles()) / hz;
        const bool jump = doubtful || !offset;
        if (!offset || could < best) // that was quicker, or time stamps are missing
            best = could;
        soonest = std::min(soonest, could);
        if (now - since > (doubtful ? 0.1 : 1)) {
            if (doubtful || soonest - best > 0.02) // it has fallen behind, as after a halt
                best = soonest;
            doubtful = false;
            soonest = 1e9;
            since = now;
        }
        // Small corrections come gradually, or the time between two packets would be wrong by all of it.
        if (jump || std::abs(best - *offset) > kSmall)
            offset = best;
        else
            *offset += std::clamp(best - *offset, -2e-5 * std::max(0.0, now - moved), 2e-5 * std::max(0.0, now - moved));
        moved = now;
    }
};

LiveSampler::LiveSampler() = default;
LiveSampler::~LiveSampler() { stop(); }

void LiveSampler::setSwo(std::optional<SwoConfig> config)
{
    {
        const std::lock_guard lock(m_mutex);
        if (m_swoWanted ? config && *m_swoWanted == *config : !config)
            return;
        m_swoWanted = config ? std::make_shared<const SwoConfig>(std::move(*config)) : nullptr;
    }
    m_wake.notify_all();
}

LiveSampler::SwoData LiveSampler::pollSwo()
{
    const std::lock_guard lock(m_mutex);
    return std::exchange(m_swoData, {});
}

void LiveSampler::programLoaded(bool others)
{
    const std::lock_guard lock(m_mutex);
    m_status.programMismatch = false;
    if (others)
        m_status.othersMismatch.assign(m_status.othersMismatch.size(), false);
}

static bool differs(Memory &mem, uint32_t address, const std::vector<uint32_t> &code, const LiveSampler::Config::Spots &spots, bool tell = true)
{
    try {
        std::vector<Memory::Op> ops;
        if (!code.empty())
            ops.push_back({address, uint32_t(code.size())});
        for (const auto &s : spots)
            ops.push_back({s.first});
        if (ops.empty())
            return false;
        const auto all = mem.batch(ops);
        for (size_t i = 0; i < all.size(); i++) {
            const auto &[at, wanted] = i < code.size() ? std::pair(address + uint32_t(4 * i), code[i]) : spots[i - code.size()];
            const uint32_t found = all[i];
            if (found == wanted)
                continue;
            if (!tell)
                return true;
            char text[120];
            std::snprintf(text, sizeof text, "The target has 0x%08x at 0x%08x, where the ELF has 0x%08x", found, at, wanted);
            log(text);
            return true;
        }
    } catch (const std::exception &error) { // some flash cannot be read while it is erased
        logProblem(std::string("Could not compare the target with the ELF: ") + error.what());
        mem.clearErrors();
        return true;
    }
    return false;
}

void LiveSampler::compareProgram(Memory &memory)
{
    const bool mismatch = differs(memory, m_codeAddress, m_code, m_spots);
    const std::lock_guard lock(m_mutex);
    m_status.programMismatch = mismatch;
}

void LiveSampler::start(Config config)
{
    stop();
    m_core = config.endpoint.core;
    m_codeAddress = config.codeAddress;
    m_code = config.code;
    m_spots = config.spots;
    {
        const std::lock_guard lock(m_mutex);
        m_stop = false;
        m_status = {};
        m_status.state = State::Connecting;
        m_batches.clear();
        m_streamBatches.clear();
        m_found.clear();
        m_foundTooMany = false;
        m_queued = 0;
        m_swoData = {};
        m_swoSetUp = nullptr;
    }
    clearErrands();
    m_thread = std::thread([this, c = std::move(config)] { run(c); });
}

void LiveSampler::stop(bool leaveHalted)
{
    {
        const std::lock_guard lock(m_mutex);
        m_stop = true;
        m_leaveHalted = leaveHalted;
    }
    m_wake.notify_all();
    if (m_thread.joinable())
        m_thread.join();
}

void LiveSampler::setVariables(std::vector<Variable> variables)
{
    {
        const std::lock_guard lock(m_mutex);
        if (*m_variables == variables)
            return;
        m_variables = std::make_shared<const std::vector<Variable>>(std::move(variables));
    }
    m_wake.notify_all();
}

std::vector<LiveSampler::Batch> LiveSampler::poll()
{
    const std::lock_guard lock(m_mutex);
    for (const auto &b : m_batches)
        m_queued -= b.rows.size();
    return std::exchange(m_batches, {});
}

std::vector<LiveSampler::Batch> LiveSampler::pollStream()
{
    const std::lock_guard lock(m_mutex);
    for (const auto &b : m_streamBatches)
        m_queued -= b.rows.size();
    return std::exchange(m_streamBatches, {});
}

void LiveSampler::setStream(std::optional<StreamSource> source)
{
    {
        const std::lock_guard lock(m_mutex);
        if (m_stream ? source && *m_stream == *source : !source)
            return;
        m_stream = source ? std::make_shared<const StreamSource>(std::move(*source)) : nullptr;
        m_streamBatches.clear();
        m_queued = 0;
        for (const auto &b : m_batches)
            m_queued += b.rows.size();
    }
    m_wake.notify_all();
}

void LiveSampler::setEvents(std::optional<EventSource> source)
{
    {
        const std::lock_guard lock(m_mutex);
        if (m_events ? source && *m_events == *source : !source)
            return;
        m_events = source ? std::make_shared<const EventSource>(*source) : nullptr;
        m_found.clear();
        m_foundTooMany = false;
    }
    m_wake.notify_all();
}

std::vector<TargetEvent> LiveSampler::pollEvents()
{
    const std::lock_guard lock(m_mutex);
    return std::exchange(m_found, {});
}

LiveSampler::Status LiveSampler::status() const
{
    const std::lock_guard lock(m_mutex);
    Status status = m_status;
    status.swoSettled = m_swoWanted == m_swoSetUp;
    return status;
}

static std::string describe(const Endpoint &e)
{
    const std::string rest = (e.serial.empty() ? "" : " " + e.serial) + ", SWD at " + std::to_string(e.swdHz / 1000) + " kHz" + (e.core ? ", core " + std::to_string(e.core) : "") + (e.pinReset ? ", with a reset through the pin" : "");
    switch (e.kind) {
    case Endpoint::Kind::CmsisDap: return "CMSIS-DAP probe" + rest;
    case Endpoint::Kind::JLink: return "J-Link" + rest;
    case Endpoint::Kind::EspJtag: return "Espressif USB JTAG" + (e.serial.empty() ? "" : " " + e.serial) + ", at " + std::to_string(e.swdHz / 1000) + " kHz";
    case Endpoint::Kind::GdbServer: return "GDB server " + e.host + ":" + std::to_string(e.port);
    case Endpoint::Kind::File: return "snapshot " + e.path;
    }
    return {};
}

// Seconds since sampling started, by the target's cycle counter if it has a usable one.
struct LiveSampler::TimeLine {
    double hz; // 0: use the host's clock
    Clock::time_point start = Clock::now();
    double now = 0;
    uint32_t cycles = 0;
    double seen = -10;
    double checkedHost = -1, checkedNow = 0; // see drifted()
    std::optional<double> broke = {}; // when the connection last failed
    bool interrupted = false; // the core was halted, so the next sample does not follow on
    unsigned earlier = 0; // restarts that an earlier connection has counted
    unsigned resets = 0; // as of the last comparison with the ELF, which was started by one
    std::optional<double> compareAt = {};
    double comparePause = 0;
    VariableList counted = {}; // for the note about the rate in the log
    size_t samples = 0, trips = 0;
    double countedFrom = 0;

    double host() const { return std::chrono::duration<double>(Clock::now() - start).count(); }
    // The program may switch to another clock, for instance some time after a reset. Compares
    // samples about a second apart with the host's clock.
    void check() { checkedHost = -1; } // start over with the next sample
    bool drifted()
    {
        const double passed = seen - checkedHost;
        if (hz <= 0 || checkedHost < 0 || passed < 1)
            return false;
        const bool wrong = std::abs((now - checkedNow) / passed - 1) > 0.05;
        checkedHost = seen;
        checkedNow = now;
        return wrong;
    }
    std::optional<double> chipStart = {}; // when the timer behind Memory::times() was at 0
    // The time of a sample by that timer. `anew` if there may have been a pause, in which it need not go on.
    double byTimer(double seconds, bool anew)
    {
        if (!chipStart || (anew && std::abs(host() - seconds - *chipStart) > 0.05))
            chipStart = std::max(now + 1e-6, host()) - seconds;
        return now = std::max(now + 1e-9, seconds + *chipStart);
    }
    // This computer's clock differs a little, so has it follow.
    void followTimer()
    {
        const double behind = host() - now;
        start += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(behind - std::clamp(behind, 0.0, 0.03)));
    }
    double at(uint32_t count)
    {
        // The counter may have wrapped if nothing was read for long, so then rejoin the
        // time line by the host's clock.
        const double h = host();
        const bool rejoin = h - seen > 1;
        now = rejoin ? std::max(now + 1e-6, h) : now + double(count - cycles) / hz;
        cycles = count;
        seen = h;
        if (rejoin || checkedHost < 0) {
            checkedHost = h;
            checkedNow = now;
        }
        return now;
    }
};

// A job's program is for the other kind of cores.
struct ChangeCores { };

void LiveSampler::run(const Config &config)
{
    const auto began = Clock::now();
    unsigned attempts = 0;
    log("Connecting: " + describe(config.endpoint));
    try {
        std::unique_ptr<Connection> connection;
        bool live = false, mismatch = false;
        std::vector<bool> others;
        double hz = 0;
        bool sleeps = false;
        Endpoint endpoint = config.endpoint;
        bool unlocked = false;
        const auto compare = [&](Memory &mem) {
            const bool recorded = connection->recorded();
            mismatch = differs(mem, config.codeAddress, config.code, recorded ? Config::Spots() : config.spots);
            others.clear();
            for (const auto &o : config.others)
                others.push_back(differs(mem, o.address, o.words, recorded ? Config::Spots() : o.spots));
        };
        const auto prepare = [&] {
            connection.reset();
            Endpoint e = endpoint;
            endpoint.pinReset = false; // once
            connection = connect(e);
            unlocked = unlocked || connection->unlocked();
            Memory &mem = connection->memory();
            live = connection->liveReads();
            connection->core().setEntry(config.entry);

            if (!live)
                connection->core().halt();
            if (connection->core().state() != RunControl::State::Held) {
                compare(mem);
            } else { // once it has started
                mismatch = false;
                others.assign(config.others.size(), false);
            }

            if (!live && !connection->recorded())
                connection->core().resume();

            hz = 0;
            try {
                if (live)
                    hz = measureClock(mem, connection->core(), sleeps);
            } catch (const std::exception &) {
                // It takes a while, and a reset may come in between. Then sampling measures again.
                const auto end = Clock::now() + std::chrono::milliseconds(200);
                while (!connection->core().recover()) {
                    if (Clock::now() > end)
                        throw;
                    pauseFor(std::chrono::milliseconds(1));
                }
            }
            if (config.catchResets)
                connection->core().catchResets(true);
        };
        // The target can be resetting itself again and again, and out of reach at times.
        TimeLine time{0};
        for (bool again = false;; again = true) {
            auto giveUp = Clock::now() + std::chrono::seconds(1);
            for (bool first = !again;; first = false) {
                try {
                    attempts++;
                    prepare();
                    break;
                } catch (const std::exception &e) {
                    logProblem(std::string("Could not connect: ") + e.what());
                    const std::lock_guard lock(m_mutex);
                    if (m_stop || (first && dynamic_cast<const Unavailable *>(&e)))
                        throw;
                    if (Clock::now() > giveUp) {
                        // Or it is kept out for good. Asking to be let in resets the chip, so do that last.
                        if (std::exchange(endpoint.mailbox, true) || dynamic_cast<const BusStuck *>(&e) || dynamic_cast<const CoreOff *>(&e))
                            throw;
                        log("If the chip has a debug mailbox, as NXP's MCX N have, asking it to let us in");
                        giveUp = Clock::now() + std::chrono::seconds(1);
                    }
                }
                pauseFor(std::chrono::milliseconds(5));
            }
            // Whoever sees that there is a connection goes by this at once, and would let a halted core run.
            auto state = RunControl::State::Running;
            auto reason = m_status.haltReason;
            uint32_t pc = 0;
            try {
                state = connection->core().state();
                if (state == RunControl::State::Halted) {
                    reason = connection->core().reason();
                    pc = connection->core().pc();
                }
            } catch (const std::exception &) { // just reset: sampling looks again
                state = RunControl::State::Running;
            }
            {
                const std::lock_guard lock(m_mutex);
                m_status.state = State::Running;
                m_status.core = state;
                m_status.haltReason = reason;
                m_status.pc = pc;
                m_status.connection = connection->name();
                m_status.liveReads = live;
                m_status.recorded = connection->recorded();
                m_status.unlocked = unlocked;
                m_status.riscv = connection->core().riscv();
                m_status.coreHz = hz;
                m_status.sleeps = sleeps;
                m_status.programMismatch = mismatch;
                m_status.othersMismatch = others;
            }
            {
                char text[60] = "";
                if (hz > 0)
                    std::snprintf(text, sizeof text, ", core clock %.2f MHz", hz / 1e6);
                const std::string details = connection->details();
                log("Connected: " + connection->name() + (details.empty() ? "" : ", " + details) + text + (attempts > 1 ? ", at attempt " + std::to_string(attempts) : "") +
                    (live ? "" : ", no reads while the core runs"));
            }
            m_started = [&](Memory &mem) { // another core has loaded its program by then
                compare(mem);
                const std::lock_guard lock(m_mutex);
                m_status.programMismatch = mismatch;
                m_status.othersMismatch = others;
            };
            time = TimeLine{.hz = hz, .start = again ? time.start : Clock::now(), .now = time.now, .earlier = time.earlier};
            if (time.now > time.host()) // it never goes back
                time.start -= std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(time.now - time.host()));
            try {
                sample(*connection, time);
                break;
            } catch (const ChangeCores &) {
                log("The program is for the chip's other kind of cores, so the chip was reset to run those. Connecting again");
            } catch (const CoresChanged &e) {
                logProblem(std::string("The chip has changed between its Arm and RISC-V cores, so connecting again: ") + e.what());
                if (connection->core().resets() + connection->core().restarts() == time.resets) { // not by a reset of ours
                    const std::lock_guard lock(m_mutex);
                    m_status.restarts++;
                    auto &times = m_status.restartTimes;
                    if (times.size() >= kMaxRestartTimes)
                        times.erase(times.begin());
                    times.push_back(std::max(time.now, time.host()));
                }
            }
            time.earlier = status().restarts;
            clearErrands();
        }
        log("Disconnected");
        finish(State::Stopped, {});
    } catch (const std::exception &e) {
        {
            const std::lock_guard lock(m_mutex);
            m_status.stuck = dynamic_cast<const BusStuck *>(&e);
        }
        char text[80];
        std::snprintf(text, sizeof text, "Stopped after %.1f s and %u attempt(s) to connect: ", std::chrono::duration<double>(Clock::now() - began).count(), attempts);
        logProblem(text + std::string(e.what()));
        finish(State::Failed, e.what());
    }
}

void LiveSampler::finish(State state, const std::string &error)
{
    const std::lock_guard lock(m_mutex);
    m_status.state = state;
    m_status.error = error;
    if (std::exchange(m_status.recorded, false)) // what comes next need not be one
        m_status.liveReads = true;
    for (const auto &job : std::exchange(m_jobs, {}))
        job->done.set_exception(std::make_exception_ptr(std::runtime_error("not connected")));
}

std::future<void> LiveSampler::post(std::function<void(Memory &, RunControl &)> f)
{
    const auto job = std::make_shared<Job>();
    job->f = std::move(f);
    auto result = job->done.get_future();
    {
        const std::lock_guard lock(m_mutex);
        if (m_status.state != State::Running || m_stop)
            throw std::runtime_error("not connected");
        m_jobs.push_back(job);
    }
    m_wake.notify_all();
    return result;
}

struct LiveSampler::Events {
    std::shared_ptr<const EventSource> source;
    EventReader reader;
    double nextTry = 0; // to open it, or to ask again
    std::string error = {}; // then it stays closed
    uint64_t bytes = 0;
    std::optional<uint32_t> haltedAt = {}; // cycle count
};

// Called with m_mutex held.
void LiveSampler::queueEvents(std::vector<TargetEvent> &found)
{
    constexpr size_t kMost = 500'000;
    if (found.empty())
        return;
    if (m_found.size() + found.size() > kMost) { // poll() is not called
        m_foundTooMany = true;
    } else {
        if (std::exchange(m_foundTooMany, false))
            m_found.push_back({.time = found.front().time});
        m_found.insert(m_found.end(), std::make_move_iterator(found.begin()), std::make_move_iterator(found.end()));
    }
    found.clear();
}

void LiveSampler::openEvents(Memory &mem, Events &events, TimeLine &time)
{
    if (!events.error.empty() || time.host() < events.nextTry || (events.reader.isOpen() && !events.reader.silent()))
        return;
    using S = Status::Events;
    if (!events.source->lastTime) {
        events.error = "compile SEGGER_SYSVIEW.c with -g, or there is no telling when the events were";
    } else if (events.reader.isOpen()) {
        events.reader.askToStart(mem);
        events.nextTry = time.host() + 0.5;
    } else {
        events.nextTry = time.host() + 0.1;
        try {
            if (events.reader.open(mem))
                events.nextTry = time.host() + 0.5;
        } catch (const std::exception &) {
            mem.clearErrors();
            mem.check(); // throws if it is the connection that failed
        }
    }
    const std::lock_guard lock(m_mutex);
    m_status.events = !events.error.empty() ? S::Failed : events.reader.isOpen() ? S::Silent : S::Waiting;
    m_status.eventsError = events.error;
    m_status.eventBuffer = events.reader.isOpen() ? events.reader.bufferSize() : 0;
}

// The core has just halted, so nothing is added to the buffer and there is time to empty it.
void LiveSampler::lastEvents(Memory &mem, Events &events, TimeLine &time)
{
    std::vector<TargetEvent> found;
    const uint32_t now = time.hz > 0 ? mem.read32(CYCCNT) : 0;
    const double t = time.hz <= 0 ? time.host() : time.now + (time.seen >= 0 ? double(now - time.cycles) / time.hz : 0);
    // One round to see what is there, one to read it, one to acknowledge that and see its time again.
    for (int round = 0; round < 6 && events.reader.isOpen(); round++) {
        std::vector<Memory::Op> ops;
        if (const auto ack = events.reader.acknowledge())
            ops.push_back(*ack);
        std::vector<uint8_t> data;
        for (const auto &r : events.reader.reads(1 << 24)) {
            const auto bytes = mem.readBytes(r.address, r.bytes);
            data.insert(data.end(), bytes.begin(), bytes.end());
        }
        events.reader.addStatus(ops);
        const auto raw = mem.batch(ops);
        events.bytes += data.size();
        if (!events.reader.finish(data, raw.data(), now, t, t, time.hz, found))
            events.reader.close();
    }
    events.haltedAt = now;
    found.push_back({.kind = TargetEvent::Kind::Paused, .cycles = now, .time = found.empty() ? t : std::max(t, found.back().time)});
    const std::lock_guard lock(m_mutex);
    m_status.eventBytes = events.bytes;
    queueEvents(found);
}

// Called with m_mutex held.
void LiveSampler::queue(std::vector<Batch> &batches, const VariableList &vars, const std::vector<double> &rows)
{
    if (rows.empty())
        return;
    if (m_queued + rows.size() > kMaxQueued) {
        m_status.dropped += rows.size() / (vars->size() + 1);
        return;
    }
    if (batches.empty() || batches.back().variables != vars)
        batches.push_back({vars, {}});
    batches.back().rows.insert(batches.back().rows.end(), rows.begin(), rows.end());
    m_queued += rows.size();
}

// Follows what is wanted, and what a reset has undone.
void LiveSampler::setUpSwo(Connection &connection, const TimeLine &time)
{
    Memory &mem = connection.memory();
    RunControl &core = connection.core();
    std::shared_ptr<const SwoConfig> wanted;
    {
        const std::lock_guard lock(m_mutex);
        wanted = m_swoWanted;
    }
    const unsigned resets = core.resets() + core.restarts();
    if (wanted == (m_swo ? m_swo->config : nullptr) && (!m_swo || m_swo->resets == resets))
        return;
    const bool again = m_swo && m_swo->config == wanted;
    if (!again && m_swo && m_swo->port) {
        m_swo->clearWatchpoints(core);
        m_swo->setup.undo(mem);
        m_swo->port->stop();
    }
    std::string error, writesError;
    if (!wanted) {
        m_swo.reset();
    } else {
        if (!again)
            m_swo = std::make_unique<Swo>(wanted);
        m_swo->resets = resets;
        m_swo->hz = time.hz > 0 ? time.hz : 1e9;
        m_swo->offset.reset();
        m_swo->doubtful = true;
        try {
            SwoPort *port = connection.swo();
            if (!port)
                throw std::runtime_error("this connection cannot receive SWO");
            if (core.number() != 0)
                throw std::runtime_error("only core 0 can send SWO so far");
            const uint32_t baud = port->start(wanted->baud);
            m_swo->decoder = {};
            m_swo->early.clear();
            log(m_swo->setup.apply(mem, *wanted, baud, time.hz));
            m_swo->port = port;
            if (!again) {
                try {
                    for (const auto &t : wanted->traced)
                        m_swo->watchpoints.push_back(core.traceWrites(t.address, t.size));
                } catch (const std::exception &e) { // the rest works without them
                    writesError = e.what();
                    mem.clearErrors();
                    m_swo->clearWatchpoints(core);
                    logProblem("Writes are not recorded: " + writesError);
                }
            }
        } catch (const std::exception &e) {
            error = e.what();
            mem.clearErrors();
            mem.check(); // throws if it is the connection that failed
            m_swo->port = nullptr;
            logProblem("No SWO: " + error);
        }
    }
    const std::lock_guard lock(m_mutex);
    m_swoSetUp = wanted;
    m_status.swo = !wanted ? Status::Swo::Off : m_swo->port ? Status::Swo::Running : Status::Swo::Failed;
    m_status.swoError = error;
    m_status.swoSteady = false;
    if (!again)
        m_status.swoWritesError = writesError;
    m_status.swoSamples = m_swo ? m_swo->setup.samples() : 0;
    if (!again)
        m_status.swoBytes = m_status.swoOverflows = m_status.swoLost = 0;
}

void LiveSampler::readSwo(Memory &mem, TimeLine &time)
{
    if (!m_swo || !m_swo->port)
        return;
    Swo &swo = *m_swo;
    if (const double now = time.host(); now >= swo.nextChange) {
        swo.setup.vary(mem);
        swo.nextChange = now + 0.02;
    }
    std::vector<SwoPort::Data> all = std::exchange(swo.early, {});
    all.push_back(swo.port->read());
    std::vector<SwoItem> items;
    const uint64_t before = swo.decoder.cycles(), bytes = swo.bytes;
    for (const auto &got : all) {
        if (got.lost)
            swo.decoder.lost();
        swo.decoder.feed(got.bytes, items);
        swo.bytes += got.bytes.size();
    }
    if (swo.bytes == bytes)
        return;
    // This is the moment by which all of it had been sent.
    const double now = time.hz > 0 ? time.at(mem.read32(CYCCNT)) : time.host();
    if (std::any_of(items.begin(), items.end(), [](const SwoItem &i) { return i.kind == SwoItem::Kind::Overflow || i.kind == SwoItem::Kind::Lost; })) {
        swo.doubtful = true;
        swo.soonest = 1e9;
        swo.since = now;
    }
    if (swo.decoder.cycles() != before)
        swo.arrived(now);
    SwoData data;
    using Kind = SwoItem::Kind;
    using Event = TargetEvent::Kind;
    for (const auto &i : items) {
        const double t = swo.at(i.cycles, now);
        switch (i.kind) {
        case Kind::Text: {
            if (data.texts.empty() || data.texts.back().port != i.id)
                data.texts.push_back({i.id, t, {}});
            for (int b = 0; b < i.size; b++)
                data.texts.back().bytes.push_back(uint8_t(i.value >> (8 * b)));
            break;
        }
        case Kind::Pc:
            if (i.value < 0xF0000000) // or it is just returning from an interrupt
                data.counters.insert(data.counters.end(), {t, double(i.value)});
            break;
        case Kind::Asleep: break;
        case Kind::Enter: data.events.push_back({.kind = Event::InterruptEnter, .id = i.id, .cycles = uint32_t(i.cycles), .time = t}); break;
        case Kind::Exit: data.events.push_back({.kind = Event::InterruptExit, .id = i.id, .cycles = uint32_t(i.cycles), .time = t}); break;
        case Kind::Return:
            if (!i.id)
                data.events.push_back({.kind = Event::Threads, .cycles = uint32_t(i.cycles), .time = t});
            break;
        case Kind::Write:
            if (const auto w = std::find(swo.watchpoints.begin(), swo.watchpoints.end(), i.id); w != swo.watchpoints.end())
                data.writes.push_back({swo.config->traced[size_t(w - swo.watchpoints.begin())].address, i.value, i.size, t});
            break;
        case Kind::Overflow: swo.overflows++; break;
        case Kind::Lost: swo.lost++; break;
        }
        if ((i.kind == Kind::Overflow || i.kind == Kind::Lost) && swo.config->interrupts)
            data.events.push_back({.time = t});
    }
    const std::lock_guard lock(m_mutex);
    m_status.swoBytes = swo.bytes;
    m_status.swoOverflows = swo.overflows;
    m_status.swoSteady = !swo.doubtful;
    m_status.swoLost = swo.lost;
    constexpr size_t kMost = 1'000'000; // pollSwo() is not called
    if (m_swoData.counters.size() + m_swoData.texts.size() + m_swoData.events.size() + m_swoData.writes.size() > kMost)
        return;
    const auto add = [](auto &to, auto &from) { to.insert(to.end(), std::make_move_iterator(from.begin()), std::make_move_iterator(from.end())); };
    add(m_swoData.texts, data.texts);
    add(m_swoData.counters, data.counters);
    add(m_swoData.events, data.events);
    add(m_swoData.writes, data.writes);
}

// The core was just halted, or goes on.
void LiveSampler::pauseSwo(Memory &mem, TimeLine &time, bool halted)
{
    if (!m_swo || !m_swo->port)
        return;
    if (halted) {
        readSwo(mem, time); // the last of it
    } else {
        m_swo->offset.reset();
        m_swo->doubtful = true;
    }
    if (m_swo->config->interrupts) {
        const double t = std::max(m_swo->last, halted ? time.now : time.host());
        const std::lock_guard lock(m_mutex);
        m_swoData.events.push_back({.kind = halted ? TargetEvent::Kind::Paused : TargetEvent::Kind::Resumed, .time = t});
    }
}

void LiveSampler::sample(Connection &connection, TimeLine &time)
{
    m_swo.reset(); // of the last connection
    time.resets = connection.core().resets() + connection.core().restarts();
    double lastError = -10, lastRestart = time.host(); // connecting may have seen one
    int errors = 0;
    unsigned restarts = connection.core().restarts();
    for (;;) {
        try {
            sampleUntilError(connection, time);
            return;
        } catch (const CoresChanged &) {
            throw;
        } catch (const std::exception &e) {
            logProblem("The connection was interrupted: " + std::string(e.what()) + connection.memory().condition());
            // Most likely the target was reset, and some boot ROMs shut the debugger out for a
            // while. If it can be reached but the same goes wrong again, that is not the reason.
            const double now = time.host();
            time.broke = time.seen >= 0 ? time.now : now;
            errors = now - lastError > 1 ? 1 : errors + 1;
            lastError = now;
            bool back = false;
            for (;;) {
                {
                    const std::lock_guard lock(m_mutex);
                    if (m_stop)
                        throw;
                }
                if ((back = connection.core().recover()) || time.host() - now > 2)
                    break;
                pauseFor(std::chrono::milliseconds(1));
            }
            // One reset can cause several errors.
            if (std::exchange(restarts, connection.core().restarts()) != connection.core().restarts())
                lastRestart = time.host();
            if (!back || (errors > 3 && time.host() - lastRestart > 2))
                throw;
            clearErrands();
            time.interrupted = true;
            time.seen = -10;
        }
    }
}

void LiveSampler::sampleUntilError(Connection &connection, TimeLine &time)
{
    Memory &mem = connection.memory();
    RunControl &core = connection.core();
    const bool live = connection.liveReads();
    std::shared_ptr<const StreamSource> source;
    std::optional<StreamReader> reader; // outlives changes to the variables
    std::optional<Events> events;       // as well
    bool halted = false, standstill = false, held = false;
    unsigned resets = core.resets(), restarts = status().restarts - time.earlier;
    time.check();
    double lastJob = -10; // a debugger tends to ask for many things in a row
    const auto swoWaits = [&] { return m_swoWanted != (m_swo ? m_swo->config : nullptr); }; // with m_mutex held
    for (;;) {
        // Is there anything to do for a debugger?
        std::deque<std::shared_ptr<Job>> jobs;
        {
            std::unique_lock lock(m_mutex);
            const auto due = [&] { return m_events != (events ? events->source : nullptr) || (events && events->error.empty()); };
            double idle = m_swo && m_swo->port ? 0.002 : 0.02;
            if (!halted)
                for (const auto &r : m_refreshers)
                    idle = std::min(idle, r.wait());
            if (halted || !live || (m_variables->empty() && !m_stream && !source && !due()))
                m_wake.wait_for(lock, std::chrono::duration<double>(idle), [&] {
                    return m_stop || !m_jobs.empty() || (halted && live && time.hz > 0 && swoWaits()) || (!halted && live && (!m_variables->empty() || m_stream || due() || swoWaits()));
                });
            if (m_stop) {
                const bool leave = m_leaveHalted;
                lock.unlock();
                if (events && live) { // so that the firmware does not go on with it for nobody
                    try {
                        events->reader.askToStop(mem);
                    } catch (const std::exception &) {
                        mem.clearErrors();
                    }
                }
                if (m_swo && m_swo->port && live) {
                    try {
                        m_swo->setup.undo(mem);
                        m_swo->port->stop();
                    } catch (const std::exception &) {
                        mem.clearErrors();
                    }
                }
                if (leave && core.state() == RunControl::State::Halted)
                    core.leaveHalted();
                else
                    core.detach();
                return;
            }
            jobs.swap(m_jobs);
        }
        bool asked = false;
        if (!jobs.empty())
            lastJob = time.host();
        while (!jobs.empty()) {
            const auto job = std::move(jobs.front());
            jobs.pop_front();
            asked = true;
            std::exception_ptr error;
            const unsigned before = core.resets();
            try {
                job->f(mem, core);
            } catch (const CoresChanged &) {
                if (core.resets() != before) // that is what came of the reset, so it worked
                    job->done.set_value();
                else
                    job->done.set_exception(std::current_exception());
                const std::lock_guard lock(m_mutex);
                m_jobs.insert(m_jobs.begin(), jobs.begin(), jobs.end());
                throw;
            } catch (const OtherCores &) {
                error = std::current_exception();
                try {
                    if (!std::exchange(job->changed, true) && connection.changeCores()) {
                        const std::lock_guard lock(m_mutex);
                        m_jobs.insert(m_jobs.begin(), jobs.begin(), jobs.end());
                        m_jobs.push_front(job);
                        throw ChangeCores();
                    }
                } catch (const std::exception &e) {
                    logProblem(std::string("Could not change the chip's cores: ") + e.what());
                }
            } catch (const std::exception &) {
                error = std::current_exception();
                try {
                    mem.clearErrors();
                    if (live || core.state() == RunControl::State::Halted)
                        mem.check();
                } catch (const std::exception &) {
                    // The core is out of reach. If that is only for a moment, try again after it.
                    const std::lock_guard lock(m_mutex);
                    m_jobs.insert(m_jobs.begin(), jobs.begin(), jobs.end());
                    if (std::exchange(job->tried, true))
                        job->done.set_exception(error);
                    else
                        m_jobs.push_front(job);
                    throw;
                }
            }
            error ? job->done.set_exception(error) : job->done.set_value();
        }

        const auto state = core.state();
        const auto broke = std::exchange(time.broke, std::nullopt);
        const bool restarted = restarts != core.restarts();
        if ((state == RunControl::State::Held) != held) {
            held = !held;
            standstill = true;
            if (!held)
                m_started(mem);
            log(!held ? "The core was started" : core.readsWhileHeld() ? "The core is off, until another core starts it or its timer wakes it" : "The core is held in reset, until another core starts it");
        }
        if (restarted) {
            restarts = core.restarts();
            standstill = true;
            if (!held)
                logProblem("The target was reset, but not from here");
            const std::lock_guard lock(m_mutex);
            m_status.restarts = time.earlier + restarts;
            auto &times = m_status.restartTimes;
            if (times.size() >= kMaxRestartTimes)
                times.erase(times.begin());
            times.push_back(broke.value_or(time.host()));
        }
        if (restarted && events)
            events->reader.close();
        if (state == RunControl::State::Halted) {
            if (!halted && events && !restarted && resets == core.resets() && time.hz > 0)
                lastEvents(mem, *events, time);
            if (!halted || asked || restarted) { // it may have moved
                const auto reason = core.reason();
                const uint32_t pc = core.pc();
                const std::lock_guard lock(m_mutex);
                m_status.core = state;
                m_status.haltReason = reason;
                m_status.pc = pc;
            }
            if (!halted)
                pauseSwo(mem, time, true);
            halted = true;
            bool waits = false;
            {
                const std::lock_guard lock(m_mutex);
                waits = swoWaits();
            }
            if (waits && live && time.hz > 0) // so that nothing is missing once it runs, such as after a reset
                setUpSwo(connection, time);
            finishErrands(mem);
            continue;
        }
        { // before anything that takes long, as the GDB server goes by this
            const std::lock_guard lock(m_mutex);
            m_status.core = state;
        }
        if (std::exchange(halted, false)) {
            // The cycle counter stood still, so rejoin the time line by the host's clock.
            pauseSwo(mem, time, false);
            time.interrupted = true;
            time.seen = -10;
            time.check();
            reader.reset();
        }

        standstill = standstill || time.drifted();
        // A reset can switch the cycle counter off, and the clock may run at another speed.
        if (live && (std::exchange(standstill, false) || resets != core.resets())) {
            resets = core.resets();
            bool sleeps = false;
            time.hz = measureClock(mem, core, sleeps, [&] {
                if (m_swo && m_swo->port) // the probe has no room for so long
                    m_swo->early.push_back(m_swo->port->read());
            });
            if (m_swo && time.hz > 0)
                m_swo->hz = time.hz;
            time.check();
            time.interrupted = true;
            time.seen = -10;
            reader.reset();
            if (events) {
                events->reader.close();
                events->haltedAt.reset();
            }
            const std::lock_guard lock(m_mutex);
            m_status.coreHz = time.hz;
            m_status.sleeps = sleeps;
        }

        // Something else may have been in RAM until the reset. A program that runs from there takes a moment to copy itself.
        if (const unsigned all = core.resets() + core.restarts(); live && std::exchange(time.resets, all) != all) {
            time.comparePause = 0.1;
            time.compareAt = time.host() + time.comparePause;
        }
        if (time.compareAt && (!held || core.readsWhileHeld()) && time.host() >= *time.compareAt) {
            time.comparePause *= 2;
            time.compareAt = time.comparePause < 2 ? std::optional(time.host() + time.comparePause) : std::nullopt;
            if (!status().programMismatch) {
                time.compareAt.reset();
            } else if (!differs(mem, m_codeAddress, m_code, m_spots, false)) {
                time.compareAt.reset();
                const std::lock_guard lock(m_mutex);
                m_status.programMismatch = false;
                log("Since the reset, the target runs this ELF");
            }
        }

        if (live && (!held || core.readsWhileHeld())) {
            setUpSwo(connection, time);
            readSwo(mem, time);
        }

        VariableList vars;
        std::shared_ptr<const EventSource> wanted;
        {
            const std::lock_guard lock(m_mutex);
            vars = m_variables;
            wanted = m_events;
            if (source != m_stream) {
                source = m_stream;
                reader.reset();
                m_status.stream = Status::Stream::Off;
                m_status.streamError.clear();
                m_status.streamHz = m_status.streamNominalHz = 0;
                m_status.streamLost = 0;
                m_status.streamOverrun = false;
            }
        }
        if (live && wanted != (events ? events->source : nullptr)) {
            if (events)
                events->reader.askToStop(mem);
            events.reset();
            if (wanted)
                events.emplace(wanted, EventReader(*wanted));
            const std::lock_guard lock(m_mutex);
            m_status.events = wanted ? Status::Events::Waiting : Status::Events::Off;
            m_status.eventsError.clear();
            m_status.eventBytes = 0;
        }
        if (!live) {
            // Only run control works.
        } else if (held && !core.readsWhileHeld()) { // nothing can be read
            pauseFor(std::chrono::milliseconds(2));
        } else if (source || (events && events->error.empty())) {
            if (source && !reader)
                reader.emplace(*source);
            sampleWithStream(mem, core, vars, source, source ? &*reader : nullptr, events ? &*events : nullptr, time);
        } else if (!vars->empty()) {
            standstill = sampleFast(mem, vars, time, core, time.host() - lastJob < 0.5);
        } else {
            finishErrands(mem);
        }
    }
}

void LiveSampler::finishErrands(Memory &mem)
{
    m_watcher.finish(mem);
    for (auto &r : m_refreshers)
        r.finish(mem);
}

void LiveSampler::clearErrands()
{
    m_watcher.clear();
    for (auto &r : m_refreshers)
        r.clear();
}

// Returns true if it ended because the cycle counter stood still.
bool LiveSampler::sampleFast(Memory &mem, const VariableList &vars, TimeLine &time, RunControl &core, bool prompt)
{
    const WordPlan words(*vars);
    std::vector<uint32_t> addresses = words.addresses();
    const size_t base = time.hz > 0 ? 1 : 0;
    // Another core can stop this one at any time, and then everything reads as 0.
    const auto flag = core.haltFlag();
    const bool guarded = core.number() > 0 && !core.riscv();
    if (guarded)
        addresses.push_back(flag.address);
    bool wasReset = false;
    const size_t width = base + addresses.size();

    std::vector<double> rows;
    double lastArrival = std::max(time.now, time.host());
    const double began = time.host();
    const bool swo = m_swo && m_swo->port;
    bool more = false; // only stopped for SWO
    double lastSwo = began;
    bool standstill = false, anew = true;
    const auto take = [&](std::span<const uint32_t> raw) {
        const auto times = mem.times();
        rows.clear();
        const size_t samples = raw.size() / width;
        const double arrival = time.host();
        if (time.counted != vars) {
            time.counted = vars;
            time.samples = time.trips = 0;
            time.countedFrom = arrival;
        } else if (time.countedFrom >= 0) {
            time.samples += samples;
            time.trips++;
            if (const double passed = arrival - time.countedFrom; passed > 5) {
                char text[160];
                std::snprintf(text, sizeof text, "Sampling %zu variables: %.0f samples/s of %zu words, %.1f samples and %.2f ms for each answer", vars->size(),
                              double(time.samples) / passed, width, double(time.samples) / double(time.trips), 1000 * passed / double(time.trips));
                log(text);
                time.countedFrom = -1; // once is enough
            }
        }
        for (size_t s = 0; s < samples; s++) {
            const uint32_t *sample = &raw[s * width];
            if (guarded && (sample[width - 1] & flag.reset)) {
                wasReset = standstill = true;
                break;
            }
            if (std::exchange(time.interrupted, false)) {
                rows.push_back(time.now + 1e-9);
                rows.insert(rows.end(), vars->size(), std::numeric_limits<double>::quiet_NaN());
                time.chipStart.reset();
            }
            if (base && sample[0] == time.cycles && time.seen >= 0) {
                standstill = true; // halted, most likely: the caller finds out
                break;
            }
            // After a reset the counter starts over, which would look like a long time.
            if (base && time.seen >= 0 && double(sample[0] - time.cycles) / time.hz > time.host() - time.seen + 0.05) {
                standstill = true;
                break;
            }
            if (base)
                time.at(sample[0]);
            else if (!times.empty())
                time.byTimer(times[s], std::exchange(anew, false));
            else // spread the packet's samples over the time it took
                time.now = lastArrival + (arrival - lastArrival) * double(s + 1) / double(samples);
            rows.push_back(time.now);
            for (size_t v = 0; v < vars->size(); v++)
                rows.push_back(words.value(v, sample + base));
        }
        if (!times.empty())
            time.followTimer();
        lastArrival = arrival;

        const std::lock_guard lock(m_mutex);
        m_status.chipTimer = !times.empty();
        queue(m_batches, vars, rows);
        standstill = standstill || time.drifted();
        // Without a cycle counter, go and look for a halt now and then.
        const bool on = !m_stop && m_variables == vars && !m_stream && m_swoWanted == (m_swo ? m_swo->config : nullptr) && (m_events != nullptr) == (m_status.events == Status::Events::Failed) && m_jobs.empty() && !standstill &&
               (((base || mem.seesHalts()) && !prompt) || arrival - began < 0.1);
        more = on && swo && arrival - lastSwo > 0.004; // the probe's buffer is small
        return on && !more;
    };
    do {
        if (std::exchange(more, false)) {
            readSwo(mem, time);
            lastSwo = lastArrival = time.host();
        }
        const bool brief = prompt || swo; // or what is under way fills its buffer meanwhile
        if (base)
            mem.repeatTimed(CYCCNT, addresses, take, brief, &m_errands);
        else
            mem.repeat(addresses, take, brief, &m_errands);
    } while (more);
    if (wasReset)
        core.noteRestart();
    return standstill;
}

// Works in rounds of a few milliseconds. Samples of the variables are spread evenly
// between pieces of the stream's data, so that they stay evenly spaced in time.
void LiveSampler::sampleWithStream(Memory &mem, RunControl &core, const VariableList &vars,
                                   const std::shared_ptr<const StreamSource> &source, StreamReader *reader,
                                   Events *events, TimeLine &time)
{
    const WordPlan words(*vars);
    const size_t base = time.hz > 0 ? 1 : 0;
    std::vector<Memory::Op> pollOps;
    if (base)
        pollOps.push_back({CYCCNT});
    for (size_t i = 0; i < words.addresses().size(); i++) {
        if (i > 0 && words.addresses()[i] == words.addresses()[i - 1] + 4)
            pollOps.back().words++;
        else
            pollOps.push_back({words.addresses()[i]});
    }

    VariableList channels;
    const auto describe = [&] {
        std::vector<Variable> list;
        for (size_t i = 0; i < reader->channels().size(); i++)
            list.push_back({source->name + ":" + std::to_string(i), source->address, reader->channels()[i]});
        channels = std::make_shared<const std::vector<Variable>>(std::move(list));
    };
    if (reader && reader->isOpen())
        describe();
    double nextTry = 0;
    bool failed = false;

    std::vector<Memory::Op> ops;
    std::vector<double> rows, streamRows;
    std::vector<uint8_t> data;
    for (;;) {
        readSwo(mem, time);
        if (reader && !reader->isOpen() && !failed && time.host() >= nextTry) {
            nextTry = time.host() + 0.1;
            std::string error;
            try {
                if (reader->open(mem))
                    describe();
            } catch (const std::exception &e) {
                mem.check(); // throws if it is the connection that failed
                error = e.what();
                failed = true;
            }
            const std::lock_guard lock(m_mutex);
            m_status.streamNominalHz = reader->nominalRate();
            m_status.streamError = error;
            m_status.stream = failed ? Status::Stream::Failed : Status::Stream::Waiting;
        }

        // Lay out the round.
        std::vector<StreamReader::Range> ranges;
        ops.clear();
        if (reader && reader->isOpen()) {
            if (const auto ack = reader->acknowledge())
                ops.push_back(*ack);
            ranges = reader->reads(8192);
        }
        size_t streamBytes = 0;
        for (const auto &r : ranges)
            streamBytes += r.bytes;
        if (events) {
            openEvents(mem, *events, time);
            if (!events->error.empty() && !reader)
                return;
        }
        const bool eventful = events && events->reader.isOpen();
        if (eventful) {
            if (const auto ack = events->reader.acknowledge())
                ops.push_back(*ack);
            for (const auto &r : events->reader.reads(8192))
                ranges.push_back({r.address, r.bytes});
        }
        size_t bytes = 0;
        for (const auto &r : ranges)
            bytes += r.bytes;
        const size_t polls = vars->empty() ? 0 : std::max<size_t>(!eventful ? 8 : events->reader.bufferSize() >= 2048 ? 32 : 16, (bytes + 127) / 128);
        const size_t piece = polls ? std::max<size_t>(4, (bytes / polls + 4) & ~size_t(3)) : 1024;
        // Errands go in between too, a few words at a time, for the same reason.
        constexpr size_t kEvery = 4;
        const size_t errand = polls ? std::max(2 * (base + words.addresses().size()), piece / 4) : 64;
        const size_t helpings = std::max<size_t>(1, polls / kEvery);
        const std::vector<uint32_t> watched = m_errands.next(2 * errand * helpings);
        const size_t helping = (watched.size() + helpings - 1) / helpings;
        size_t asked = 0;
        const auto ask = [&](size_t count) {
            for (size_t k = 0; k < count; k++, asked++) {
                if (k > 0 && watched[asked] == watched[asked - 1] + 4)
                    ops.back().words++;
                else
                    ops.push_back({watched[asked]});
            }
        };
        struct Piece { size_t skip, bytes, watched; }; // within the words read
        std::vector<Piece> pieces;
        size_t range = 0, done = 0;
        for (size_t i = 0; i < polls || range < ranges.size(); i++) {
            if (i < polls)
                ops.insert(ops.end(), pollOps.begin(), pollOps.end());
            size_t n = 0, skip = 0;
            if (range < ranges.size()) {
                const uint32_t address = ranges[range].address + uint32_t(done);
                skip = address & 3;
                n = std::min(piece, ranges[range].bytes - done);
                if (n > 4 && done + n < ranges[range].bytes) // end on a word, so none is read twice
                    n -= (address + n) & 3;
                ops.push_back({address & ~3u, uint32_t((skip + n + 3) / 4)});
                done += n;
                if (done == ranges[range].bytes) {
                    range++;
                    done = 0;
                }
            }
            const size_t extra = i % kEvery == kEvery - 1 || !polls ? std::min(helping, watched.size() - asked) : 0;
            ask(extra);
            pieces.push_back({skip, n, extra});
        }
        if (asked < watched.size()) { // there were no pieces
            pieces.push_back({0, 0, watched.size() - asked});
            ask(watched.size() - asked);
        }
        if (reader && reader->isOpen()) {
            if (base)
                ops.push_back({CYCCNT});
            ops.push_back(reader->status());
        }
        if (eventful) {
            events->reader.addStatus(ops);
            if (base)
                ops.push_back({CYCCNT});
        }
        const auto flag = core.haltFlag();
        if (flag.address)
            ops.push_back({flag.address});

        const double began = time.host();
        std::vector<uint32_t> raw;
        try {
            raw = mem.batch(ops);
        } catch (const std::exception &) {
            if (watched.empty())
                throw;
            mem.clearErrors();
            mem.check(); // throws if it is the connection that failed
            m_errands.failed();
            continue;
        }
        if (flag.address && (raw.back() & flag.reset)) {
            core.noteRestart();
            m_errands.dropped();
            return;
        }
        if (flag.address ? (raw.back() & flag.halted) != 0 : core.state() == RunControl::State::Halted) // halted, so this round's times mean nothing
        {
            m_errands.dropped();
            return;
        }
        const double ended = time.host();

        // Take it apart again.
        rows.clear();
        streamRows.clear();
        data.clear();
        std::vector<uint32_t> seen;
        const uint32_t *p = raw.data();
        for (size_t i = 0; i < pieces.size(); i++) {
            if (i < polls) {
                if (std::exchange(time.interrupted, false)) {
                    rows.push_back(time.now + 1e-9);
                    rows.insert(rows.end(), vars->size(), std::numeric_limits<double>::quiet_NaN());
                }
                rows.push_back(base ? time.at(p[0]) : began + (ended - began) * double(i + 1) / double(polls));
                for (size_t v = 0; v < vars->size(); v++)
                    rows.push_back(words.value(v, p + base));
                p += base + words.addresses().size();
            }
            if (pieces[i].bytes) {
                const auto *b = reinterpret_cast<const uint8_t *>(p) + pieces[i].skip;
                data.insert(data.end(), b, b + pieces[i].bytes);
                p += (pieces[i].skip + pieces[i].bytes + 3) / 4;
            }
            seen.insert(seen.end(), p, p + pieces[i].watched);
            p += pieces[i].watched;
        }
        if (!watched.empty())
            m_errands.done(seen);
        if (reader && reader->isOpen()) {
            const double t = base ? time.at(*p++) : ended;
            reader->finish({data.begin(), data.begin() + ptrdiff_t(streamBytes)}, p, t, streamRows);
            p += reader->status().words;
        }
        std::vector<TargetEvent> found;
        if (eventful) {
            const uint32_t now = base ? p[EventReader::kStatusWords] : 0;
            const double t = base ? time.at(now) : ended, start = t - (ended - began);
            if (const auto from = std::exchange(events->haltedAt, std::nullopt)) { // it stood still, so this is exact
                const double resumed = base ? t - double(now - *from) / time.hz : start;
                events->reader.resumed(resumed);
                found.push_back({.kind = TargetEvent::Kind::Resumed, .cycles = *from, .time = resumed});
            }
            if (!events->reader.finish(std::span(data).subspan(streamBytes), p, now, start, t, time.hz, found)) {
                events->reader.close();
                found.push_back({.time = t}); // some are lost
            }
            events->bytes += data.size() - streamBytes;
        }
        if (!base)
            time.now = ended;

        {
            std::unique_lock lock(m_mutex);
            queue(m_batches, vars, rows);
            queueEvents(found);
            if (events) {
                m_status.eventBytes = events->bytes;
                m_status.eventsOtherClock = events->reader.otherClock();
                m_status.eventsError = events->error;
                m_status.events = !events->error.empty() ? Status::Events::Failed : !events->reader.isOpen() ? Status::Events::Waiting
                                : events->reader.silent() ? Status::Events::Silent : Status::Events::Running;
            }
            if (m_stop || m_variables != vars || m_stream != source || m_events != (events ? events->source : nullptr) || m_swoWanted != (m_swo ? m_swo->config : nullptr) || !m_jobs.empty()) {
                if (m_stream == source && channels)
                    queue(m_streamBatches, channels, streamRows);
                return;
            }
            if (channels)
                queue(m_streamBatches, channels, streamRows);
            if (reader && reader->isOpen()) {
                m_status.streamHz = reader->rate();
                m_status.streamLost = reader->lost();
                m_status.streamBytes += streamBytes;
                m_status.streamOverrun = reader->overrun();
                m_status.stream = reader->rate() > 0 ? Status::Stream::Running : Status::Stream::Measuring;
            } else if (vars->empty() && !eventful) { // nothing to do for now
                m_wake.wait_for(lock, std::chrono::milliseconds(failed ? 1000 : 50));
            }
        }
        // Leave the probe a little time off when there is next to nothing to read.
        if (vars->empty() && bytes < 256)
            pauseFor(std::chrono::microseconds(200));
    }
}

} // namespace probe
