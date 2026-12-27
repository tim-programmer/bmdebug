// Samples variables on a background thread, as fast as the probe allows.
#pragma once
#include "probe/variables.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace probe {

class CmsisDap;
class MemAp;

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

    // Never resets or halts the target. Its only writes switch on the cycle counter.
    void start(Config config);
    void stop();
    // Can be called while running; an empty list pauses sampling.
    void setVariables(std::vector<Variable> variables);

    // Hands over what has arrived since the last call.
    std::vector<Batch> poll();
    Status status() const;

private:
    void run(const Config &config);
    void sample(CmsisDap &dap, MemAp &mem);

    mutable std::mutex m_mutex;
    std::condition_variable m_wake;
    std::thread m_thread;
    // Guarded by m_mutex.
    VariableList m_variables = std::make_shared<std::vector<Variable>>();
    bool m_stop = false;
    Status m_status;
    std::vector<Batch> m_batches;
    size_t m_queued = 0; // doubles in m_batches
};

} // namespace probe
