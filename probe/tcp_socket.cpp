#include "probe/tcp_socket.h"

#include <stdexcept>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <mstcpip.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace probe {
namespace {

#ifdef _WIN32
using Handle = SOCKET;
using Size = int;
constexpr int kInProgress = WSAEWOULDBLOCK, kAgain = WSAEWOULDBLOCK, kInterrupted = WSAEINTR, kTimedOut = WSAETIMEDOUT;
constexpr int kNoSignal = 0;
int lastError() { return WSAGetLastError(); }
void closeHandle(Handle s) { closesocket(s); }
int pollOne(pollfd &p, int timeoutMs) { return WSAPoll(&p, 1, timeoutMs); }
std::string lookupError(int rc) { return std::system_category().message(rc); }
void start()
{
    static const int rc = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data);
    }();
    if (rc)
        throw std::runtime_error("no network: " + std::system_category().message(rc));
}
#else
using Handle = int;
using Size = size_t;
constexpr int kInProgress = EINPROGRESS, kAgain = EAGAIN, kInterrupted = EINTR, kTimedOut = ETIMEDOUT;
constexpr int kNoSignal = MSG_NOSIGNAL;
int lastError() { return errno; }
void closeHandle(Handle s) { close(s); }
int pollOne(pollfd &p, int timeoutMs) { return poll(&p, 1, timeoutMs); }
std::string lookupError(int rc) { return gai_strerror(rc); }
void start() { }
#endif

std::string reason(int error) { return std::system_category().message(error); }

void set(Handle s, int level, int option)
{
    const int on = 1;
    setsockopt(s, level, option, reinterpret_cast<const char *>(&on), sizeof on);
}

// The other side may not send its next reply before the last one is acknowledged, unless it asked for that (TCP_NODELAY).
// That usually takes 40 ms, as it could go along with something that we send.
void acknowledgeAtOnce(Handle s)
{
#ifdef _WIN32
    TCP_ACK_FREQUENCY_PARAMETERS every{1};
    DWORD none = 0;
    WSAIoctl(s, SIO_TCP_SET_ACK_FREQUENCY, &every, sizeof every, nullptr, 0, &none, nullptr, nullptr); // Windows 10 and later
#else
    set(s, IPPROTO_TCP, TCP_QUICKACK);
#endif
}

} // namespace

TcpSocket::~TcpSocket()
{
    if (*this)
        closeHandle(Handle(m_handle));
}

TcpSocket::TcpSocket(TcpSocket &&other) noexcept : m_handle(std::exchange(other.m_handle, kNone)) { }

TcpSocket &TcpSocket::operator=(TcpSocket &&other) noexcept
{
    std::swap(m_handle, other.m_handle);
    return *this;
}

TcpSocket TcpSocket::create(int family, int type, int protocol)
{
#ifdef _WIN32
    return TcpSocket(intptr_t(WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT)));
#else
    return TcpSocket(socket(family, type | SOCK_CLOEXEC, protocol)); // GDB must not get it
#endif
}

void TcpSocket::setUp()
{
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket(Handle(m_handle), FIONBIO, &on);
#else
    fcntl(Handle(m_handle), F_SETFL, fcntl(Handle(m_handle), F_GETFL) | O_NONBLOCK);
#endif
    // Without this, every request can wait 40 ms for an acknowledgement.
    set(Handle(m_handle), IPPROTO_TCP, TCP_NODELAY);
    acknowledgeAtOnce(Handle(m_handle));
}

bool TcpSocket::wait(short events, int timeoutMs) const
{
    pollfd p{Handle(m_handle), events, 0};
    return pollOne(p, timeoutMs) > 0;
}

TcpSocket TcpSocket::connect(const std::string &host, uint16_t port, int timeoutMs)
{
    start();
    addrinfo hints{}, *list;
    hints.ai_socktype = SOCK_STREAM;
    if (const int rc = getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &list))
        throw std::runtime_error("cannot find " + host + ": " + lookupError(rc));
    int error = 0;
    TcpSocket s;
    for (const addrinfo *a = list; a && !s; a = a->ai_next) {
        s = create(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (!s) {
            error = lastError();
            continue;
        }
        s.setUp();
        error = ::connect(Handle(s.m_handle), a->ai_addr, socklen_t(a->ai_addrlen)) ? lastError() : 0;
        if (error == kInProgress) {
            socklen_t size = sizeof error;
            if (!s.wait(POLLOUT, timeoutMs))
                error = kTimedOut;
            else
                getsockopt(Handle(s.m_handle), SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &size);
        }
        if (error)
            TcpSocket(std::move(s)); // closed, and on to the next
        else
            acknowledgeAtOnce(Handle(s.m_handle)); // again, in case that it only counts from now on
    }
    freeaddrinfo(list);
    if (!s)
        throw std::runtime_error(reason(error));
    return s;
}

TcpSocket TcpSocket::listen(uint16_t port)
{
    start();
    TcpSocket s = create(AF_INET, SOCK_STREAM, 0);
    if (!s)
        throw std::runtime_error(reason(lastError()));
#ifdef _WIN32
    set(Handle(s.m_handle), SOL_SOCKET, SO_EXCLUSIVEADDRUSE); // or another program could take it over
#else
    set(Handle(s.m_handle), SOL_SOCKET, SO_REUSEADDR);
#endif
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (bind(Handle(s.m_handle), reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 || ::listen(Handle(s.m_handle), 1) != 0)
        throw std::runtime_error(reason(lastError()));
    return s;
}

uint16_t TcpSocket::port() const
{
    sockaddr_in address{};
    socklen_t size = sizeof address;
    getsockname(Handle(m_handle), reinterpret_cast<sockaddr *>(&address), &size);
    return ntohs(address.sin_port);
}

TcpSocket TcpSocket::accept(int timeoutMs)
{
    if (!wait(POLLIN, timeoutMs))
        return {};
#ifdef _WIN32
    TcpSocket s(intptr_t(::accept(Handle(m_handle), nullptr, nullptr)));
    if (s)
        SetHandleInformation(reinterpret_cast<HANDLE>(s.m_handle), HANDLE_FLAG_INHERIT, 0);
#else
    TcpSocket s(accept4(Handle(m_handle), nullptr, nullptr, SOCK_CLOEXEC));
#endif
    if (s)
        s.setUp();
    return s;
}

void TcpSocket::send(std::string_view data, int timeoutMs)
{
    while (!data.empty()) {
        const auto n = ::send(Handle(m_handle), data.data(), Size(data.size()), kNoSignal);
        if (n > 0) {
            data.remove_prefix(size_t(n));
            continue;
        }
        const int error = lastError();
        if (n == 0 || (error != kAgain && error != kInterrupted) || !wait(POLLOUT, timeoutMs))
            throw std::runtime_error("lost the connection");
    }
}

std::optional<std::string_view> TcpSocket::receive(char *buffer, size_t size, int timeoutMs)
{
    pollfd p{Handle(m_handle), POLLIN, 0};
    const int ready = pollOne(p, timeoutMs);
    if (ready < 0 && lastError() == kInterrupted)
        return std::string_view();
    if (ready <= 0)
        return std::nullopt;
    const auto n = recv(Handle(m_handle), buffer, Size(size), 0);
    const int error = n < 0 ? lastError() : 0;
    if (n == 0 || (n < 0 && error != kAgain && error != kInterrupted))
        throw std::runtime_error("the other side closed the connection");
#ifndef _WIN32
    acknowledgeAtOnce(Handle(m_handle)); // Linux forgets it
#endif
    return std::string_view(buffer, n > 0 ? size_t(n) : 0);
}

} // namespace probe
