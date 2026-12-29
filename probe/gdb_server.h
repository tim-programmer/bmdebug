// GDB remote protocol server on localhost. It shares the sampler's probe connection, so
// plots keep running while GDB debugs.
#pragma once
#include "probe/live_sampler.h"
#include "probe/tcp_socket.h"

#include <atomic>
#include <cstdint>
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

    // When this ends, a halted core stays halted instead of running on.
    void leaveHalted() { m_leaveHalted = true; }

    uint16_t port() const { return m_port; }
    bool connected() const { return m_connected; }

private:
    void run();

    LiveSampler &m_sampler;
    TcpSocket m_listener;
    uint16_t m_port = 0;
    std::atomic<bool> m_stop = false, m_connected = false, m_leaveHalted = false;
    std::thread m_thread;
};

} // namespace probe
