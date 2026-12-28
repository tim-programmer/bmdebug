// Samples variables, and follows one stream, on a background thread.
#pragma once
#include "probe/stream.h"
#include "probe/variables.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace probe {

class CmsisDap;

using VariableList = std::shared_ptr<const std::vector<Variable>>;

class LiveSampler {
public:
    struct Config {
        std::string serial; // empty: the only probe
        uint32_t swdHz = 8'000'000;
        // Compared with target memory once connected; leave `code` empty to skip.
        uint32_t codeAddress = 0;
        std::vector<uint32_t> code;
    };

    enum class State { Stopped, Connecting, Running, Failed };

    struct Status {
        State state = State::Stopped;
        std::string error, probeName;
        double coreHz = 0;            // 0: no usable cycle counter, so times come from the host
        bool programMismatch = false; // target memory differs from Config::code

        enum class Stream { Off, Waiting, Measuring, Running, Failed };
        Stream stream = Stream::Off;
        std::string streamError;
        double streamHz = 0, streamNominalHz = 0; // measured, and as the firmware says (or 0)
        uint64_t streamLost = 0;                  // frames; an estimate for RTT
        bool streamOverrun = false;               // see StreamReader::overrun()

        uint64_t dropped = 0;         // samples thrown away because poll() was not called
    };

    // Rows of time in seconds since start() followed by one value per variable.
    struct Batch {
        VariableList variables;
        std::vector<double> rows;
    };

    LiveSampler() = default;
    ~LiveSampler() { stop(); }
    LiveSampler(const LiveSampler &) = delete;
    LiveSampler &operator=(const LiveSampler &) = delete;

    // Never resets or halts the target. It writes only to switch on the cycle counter
    // and, for an RTT stream, to move that buffer's read position.
    void start(Config config);
    void stop();
    // Can be called while running; an empty list pauses sampling.
    void setVariables(std::vector<Variable> variables);

    void setStream(std::optional<StreamSource> source);

    // Hands over what has arrived since the last call.
    std::vector<Batch> poll();
    std::vector<Batch> pollStream(); // one "variable" per channel, on the same time line
    Status status() const;

private:
    void run(const Config &config);
    struct TimeLine;
    void sample(CmsisDap &dap, MemAp &mem);
    void sampleFast(CmsisDap &dap, MemAp &mem, const VariableList &vars, TimeLine &time);
    void sampleWithStream(MemAp &mem, const VariableList &vars, const std::shared_ptr<const StreamSource> &source,
                          StreamReader &reader, TimeLine &time);
    void queue(std::vector<Batch> &batches, const VariableList &vars, const std::vector<double> &rows);

    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::thread m_thread;
    // Guarded by m_mutex.
    VariableList m_variables = std::make_shared<std::vector<Variable>>();
    std::shared_ptr<const StreamSource> m_stream;
    bool m_stop = false;
    Status m_status;
    std::vector<Batch> m_batches, m_streamBatches;
    size_t m_queued = 0; // doubles in both
};

} // namespace probe
