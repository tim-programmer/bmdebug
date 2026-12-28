// A TCP connection, on Linux and Windows.
#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace probe {

class TcpSocket {
public:
    TcpSocket() = default; // none
    ~TcpSocket();
    TcpSocket(TcpSocket &&other) noexcept;
    TcpSocket &operator=(TcpSocket &&other) noexcept;
    explicit operator bool() const { return m_handle != kNone; }

    // These throw std::runtime_error with the reason.
    static TcpSocket connect(const std::string &host, uint16_t port, int timeoutMs);
    static TcpSocket listen(uint16_t port); // for this computer only. 0 picks a free one

    uint16_t port() const; // of a listening one
    TcpSocket accept(int timeoutMs);

    // Throws if the other side has gone, or takes nothing for that long.
    void send(std::string_view data, int timeoutMs);
    // What arrives first, which can be empty for no reason. Nothing if that takes too long. Throws
    // if the other side has closed the connection.
    std::optional<std::string_view> receive(char *buffer, size_t size, int timeoutMs);

private:
    static constexpr intptr_t kNone = -1; // also INVALID_SOCKET
    explicit TcpSocket(intptr_t handle) : m_handle(handle) { }
    static TcpSocket create(int family, int type, int protocol);
    void setUp(); // not to wait by itself, and to send at once
    bool wait(short events, int timeoutMs) const;

    intptr_t m_handle = kNone;
};

} // namespace probe
