// Samples variables, and follows one stream, on a background thread.
#pragma once
#include "probe/connection.h"
#include "probe/stream.h"
#include "probe/swo.h"
#include "probe/sysview.h"
#include "probe/variables.h"
#include "probe/watcher.h"

#include <array>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace probe {

using VariableList = std::shared_ptr<const std::vector<Variable>>;

class LiveSampler {
public:
    struct Config {
        Endpoint endpoint;
        // Compared with target memory once connected; leave `code` empty to skip.
        uint32_t codeAddress = 0;
        std::vector<uint32_t> code;
        using Spots = std::vector<std::pair<uint32_t, uint32_t>>;
        Spots spots; // see Program. Not compared with recordings, which may not have them
        uint32_t entry = 0; // see RunControl::setEntry()
        bool catchResets = false; // see RunControl, if the connection can
        struct Code {
            uint32_t address = 0;
            std::vector<uint32_t> words;
            Spots spots;
        };
        std::vector<Code> others; // of more programs, compared in the same way
    };

    enum class State { Stopped, Connecting, Running, Failed };

    struct Status {
        State state = State::Stopped;
        std::string error, connection;
        bool unlocked = false; // see Connection::unlocked()
        bool riscv = false;    // see RunControl::riscv()
        bool stuck = false; // failed, and only the reset pin will help: see BusStuck
        RunControl::State core = RunControl::State::Running;
        RunControl::Reason haltReason = RunControl::Reason::None;
        uint32_t pc = 0;       // while halted
        unsigned restarts = 0; // resets that did not come from here
        std::vector<double> restartTimes; // of the latest, on the time line of the samples
        bool recorded = false; // see Connection::recorded()
        bool liveReads = true; // false: nothing can be sampled over this connection
        double coreHz = 0;            // 0: no usable cycle counter, so times come from the host
        bool chipTimer = false;       // it has none, but the times of samples come from another timer of the chip
        bool sleeps = false;          // which is because it stands still while the core sleeps
        bool programMismatch = false; // target memory differs from Config::code
        std::vector<bool> othersMismatch; // the same for Config::others

        enum class Stream { Off, Waiting, Measuring, Running, Failed };
        Stream stream = Stream::Off;
        std::string streamError;
        double streamHz = 0, streamNominalHz = 0; // measured, and as the firmware says (or 0)
        uint64_t streamLost = 0;                  // frames; an estimate for RTT
        uint64_t streamBytes = 0;                 // received since start()
        bool streamOverrun = false;               // see StreamReader::overrun()

        enum class Events { Off, Waiting, Silent, Running, Failed } events = Events::Off; // Silent: asked, but no answer
        std::string eventsError;
        bool eventsOtherClock = false; // their times are by a clock of the firmware, not the cycle counter
        uint64_t eventBytes = 0; // received so far
        uint32_t eventBuffer = 0; // its size in bytes

        enum class Swo { Off, Running, Failed } swo = Swo::Off;
        std::string swoError;
        uint64_t swoBytes = 0;     // received so far
        uint64_t swoOverflows = 0; // times that the chip had too much to say
        uint64_t swoLost = 0;      // times that bytes were missing or made no sense
        std::string swoWritesError; // why SwoConfig::traced is not sent, if so
        bool swoSteady = false;    // its times are exact: a moment after it was set up, or the core ran on
        bool swoSettled = true;     // setSwo() has taken effect, or failed
        double swoSamples = 0;     // of the program counter, per second, as set up

        uint64_t dropped = 0;         // samples thrown away because poll() was not called
    };

    // Rows of time in seconds since start() followed by one value per variable.
    struct Batch {
        VariableList variables;
        std::vector<double> rows;
    };

    LiveSampler();
    ~LiveSampler();
    LiveSampler(const LiveSampler &) = delete;
    LiveSampler &operator=(const LiveSampler &) = delete;

    // Does not reset or halt the target by itself, but call() can, and so do most GDB
    // servers for a moment on connecting. It writes only to switch on the cycle counter and,
    // for an RTT stream, to move that buffer's read position. For events see setEvents().
    void start(Config config);
    unsigned core() const { return m_core; } // that the last start() asked for
    // Lets a halted core run, unless it is to be left as it is.
    void stop(bool leaveHalted = false);
    // Can be called while running; an empty list pauses sampling.
    void setVariables(std::vector<Variable> variables);

    void setStream(std::optional<StreamSource> source);
    // Has the firmware record events, and collects them. Writes to its SystemView buffers.
    void setEvents(std::optional<EventSource> source);

    // Receives what the chip sends by itself. Changes debug registers for that.
    void setSwo(std::optional<SwoConfig> config);
    struct SwoData {
        struct Text {
            uint32_t port;
            double time;
            Bytes bytes;
        };
        std::vector<Text> texts;
        std::vector<double> counters;      // of the program: time and address, over and over
        std::vector<TargetEvent> events;   // interrupts
        struct Write {
            uint32_t address; // as in SwoConfig::traced
            uint32_t value;
            uint8_t size;      // can be less than that of the variable, if only a part was written
            double time;
        };
        std::vector<Write> writes;
    };
    SwoData pollSwo(); // on the time line of the samples

    // Runs `f` on the sampling thread, between samples, and waits for it. Rethrows what `f`
    // throws, and throws if there is no connection. Sampling pauses while the core is
    // halted. Stopping removes breakpoints and lets the core run.
    void call(std::function<void(Memory &, RunControl &)> f) { post(std::move(f)).get(); }
    // The same without waiting.
    std::future<void> post(std::function<void(Memory &, RunControl &)> f);

    // The target now holds this program, so Status::programMismatch no longer applies.
    void programLoaded(bool others = false); // and all the others
    // Finds out again whether the target holds the program of Config::code. Only from within call().
    void compareProgram(Memory &memory);

    // Reads words for display in between samples. They are only read while connected.
    Watcher &watcher() { return m_watcher; }
    // The same, each at its own rate. These come after the above.
    static constexpr size_t kRefreshers = 4;
    Refresher &refresher(size_t i) { return m_refreshers[i]; }

    // Hands over what has arrived since the last call.
    std::vector<Batch> poll();
    std::vector<Batch> pollStream(); // one "variable" per channel, on the same time line
    std::vector<TargetEvent> pollEvents(); // on the same time line
    Status status() const;

private:
    void run(const Config &config);
    struct TimeLine;
    struct Job {
        std::function<void(Memory &, RunControl &)> f;
        std::promise<void> done;
        bool tried = false, changed = false; // the second: it had the chip change its cores
    };
    void sample(Connection &connection, TimeLine &time);
    void sampleUntilError(Connection &connection, TimeLine &time);
    void finish(State state, const std::string &error);
    struct Events;
    struct Swo;
    void setUpSwo(Connection &connection, const TimeLine &time);
    void readSwo(Memory &mem, TimeLine &time);
    void pauseSwo(Memory &mem, TimeLine &time, bool halted);
    std::unique_ptr<Swo> m_swo; // for the thread
    bool sampleFast(Memory &mem, const VariableList &vars, TimeLine &time, RunControl &core, bool prompt);
    std::function<void(Memory &)> m_started; // for when another core has started this one
    // With a stream, events, or both.
    void sampleWithStream(Memory &mem, RunControl &core, const VariableList &vars, const std::shared_ptr<const StreamSource> &source,
                          StreamReader *reader, Events *events, TimeLine &time);
    void openEvents(Memory &mem, Events &events, TimeLine &time);
    void lastEvents(Memory &mem, Events &events, TimeLine &time);
    void queueEvents(std::vector<TargetEvent> &found);
    void queue(std::vector<Batch> &batches, const VariableList &vars, const std::vector<double> &rows);

    void finishErrands(Memory &mem); // all that is due, in one go
    void clearErrands();
    Watcher m_watcher;
    std::array<Refresher, kRefreshers> m_refreshers;
    ErrandQueue m_errands{{&m_watcher, &m_refreshers[0], &m_refreshers[1], &m_refreshers[2], &m_refreshers[3]}}; // for the thread
    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    uint32_t m_codeAddress = 0; // these change only while the thread does not run
    std::vector<uint32_t> m_code;
    Config::Spots m_spots;
    std::thread m_thread;
    // Guarded by m_mutex.
    VariableList m_variables = std::make_shared<std::vector<Variable>>();
    std::shared_ptr<const StreamSource> m_stream;
    std::shared_ptr<const EventSource> m_events;
    std::vector<TargetEvent> m_found;
    std::shared_ptr<const SwoConfig> m_swoWanted, m_swoSetUp; // the latter: the last one that was tried
    SwoData m_swoData;
    bool m_foundTooMany = false;
    std::deque<std::shared_ptr<Job>> m_jobs;
    bool m_stop = false, m_leaveHalted = false;
    Status m_status;
    std::vector<Batch> m_batches, m_streamBatches;
    size_t m_queued = 0; // doubles in both
    unsigned m_core = 0;
};

} // namespace probe
