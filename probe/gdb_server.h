// GDB remote protocol server on localhost. It shares the sampler's probe connection, so
// plots keep running while GDB debugs.
#pragma once
#include "probe/flash.h"
#include "probe/live_sampler.h"
#include "probe/tcp_socket.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace probe {

class GdbServer {
public:
    // Listens at once and throws if the port is taken. Port 0 picks a free one.
    GdbServer(LiveSampler &sampler, uint16_t port);
    ~GdbServer();
    GdbServer(const GdbServer &) = delete;
    GdbServer &operator=(const GdbServer &) = delete;

    // What GDB can be told beyond the core itself. Without it there is one thread and no flash.
    struct Target {
        Program program;                   // its RTOS tasks are GDB's threads
        std::vector<FlashAlgorithm> flash; // GDB's "load" can program this
        uint32_t currentTask = 0;          // where the running task's id is, for when there is no `program`
    };
    void setTarget(std::shared_ptr<const Target> target); // counts from the next connection on

    // Whether the core halts when the program faults. Counts from the next connection on.
    void catchFaults(bool on) { m_catchFaults = on; }

    // When this ends, a halted core stays halted instead of running on.
    void leaveHalted() { m_leaveHalted = true; }

    uint16_t port() const { return m_port; }
    bool connected() const { return m_connected; }

private:
    void run();

    LiveSampler &m_sampler;
    TcpSocket m_listener;
    uint16_t m_port = 0;
    std::atomic<bool> m_stop = false, m_connected = false, m_leaveHalted = false, m_catchFaults = true;
    std::mutex m_mutex;
    std::shared_ptr<const Target> m_target;
    std::thread m_thread;
};

} // namespace probe
