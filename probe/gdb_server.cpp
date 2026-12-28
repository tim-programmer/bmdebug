#include "probe/gdb_server.h"
#include "probe/rsp.h"
#include "probe/saved_context.h"

#include <algorithm>
#include <arpa/inet.h>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <netinet/tcp.h>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace probe {
namespace {

using rsp::hex, rsp::unhex;
const std::string kNoReply = "\1"; // answered already, or to be answered at the next halt
using State = RunControl::State;
using Reason = RunControl::Reason;

struct Reg {
    const char *name;
    uint8_t number; // in DCRSR; for D registers the first S register
    uint8_t bits;
    uint8_t shift;  // position within CONTROL/FAULTMASK/BASEPRI/PRIMASK
};

std::vector<Reg> registers(bool fpu)
{
    static const char *const core[] = {"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8",
                                       "r9", "r10", "r11", "r12", "sp", "lr", "pc", "xpsr"};
    static const char *const d[] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7",
                                    "d8", "d9", "d10", "d11", "d12", "d13", "d14", "d15"};
    std::vector<Reg> regs;
    for (uint8_t i = 0; i < 17; i++)
        regs.push_back({core[i], i, 32, 0});
    regs.insert(regs.end(), {{"msp", 17, 32, 0}, {"psp", 18, 32, 0}, {"primask", 20, 8, 0},
                             {"basepri", 20, 8, 8}, {"faultmask", 20, 8, 16}, {"control", 20, 8, 24}});
    if (fpu) {
        for (uint8_t i = 0; i < 16; i++)
            regs.push_back({d[i], uint8_t(64 + 2 * i), 64, 0});
        regs.push_back({"fpscr", 33, 32, 0});
    }
    return regs;
}

std::string targetXml(const std::vector<Reg> &regs)
{
    std::string xml = "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\"><target version=\"1.0\">"
                      "<architecture>arm</architecture><feature name=\"org.gnu.gdb.arm.m-profile\">";
    for (const Reg &r : regs) {
        const std::string name = r.name;
        if (name == "msp")
            xml += "</feature><feature name=\"org.gnu.gdb.arm.m-system\">";
        if (name == "d0")
            xml += "</feature><feature name=\"org.gnu.gdb.arm.vfp\">";
        xml += "<reg name=\"" + name + "\" bitsize=\"" + std::to_string(r.bits) + "\"";
        if (name == "sp" || name == "msp" || name == "psp")
            xml += " type=\"data_ptr\"";
        if (name == "pc")
            xml += " type=\"code_ptr\"";
        if (r.bits == 64)
            xml += " type=\"ieee_double\"";
        xml += "/>";
    }
    return xml + "</feature></target>";
}

// Takes a hex number off the front of `s`, along with the separator after it.
uint32_t number(std::string_view &s)
{
    uint32_t v = 0;
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (error != std::errc())
        throw std::runtime_error("bad number");
    s.remove_prefix(std::min(s.size(), size_t(end - s.data()) + 1));
    return v;
}

void needHalt(RunControl &c)
{
    if (c.state() != State::Halted)
        throw std::runtime_error("the core is running");
}

class Session {
public:
    Session(LiveSampler &sampler, int fd) : m_sampler(sampler), m_fd(fd) { }

    void run(const std::atomic<bool> &stop);

private:
    void loop(const std::atomic<bool> &stop);
    enum class Input { Packet, Break, Nothing, Closed };
    Input receive(std::string &packet, int timeoutMs);
    void send(const std::string &payload);
    void sendRaw(const char *data, size_t n);
    void core(const std::function<void(Memory &, RunControl &)> &f) { m_sampler.call(f); }

    std::string handle(std::string_view packet); // may be kNoReply
    std::string stopReply();
    std::string readRegisters(size_t first, size_t count);
    void writeRegisters(size_t first, const std::vector<uint8_t> &data);
    std::string point(std::string_view packet);
    std::string monitor(const std::string &command);
    void go(bool step);

    LiveSampler &m_sampler;
    int m_fd;
    std::string m_buffer;
    bool m_ack = true, m_running = false, m_fresh = false, m_done = false;
    std::chrono::steady_clock::time_point m_interrupted; // when it was not running
    std::vector<Reg> m_regs;
    // Shown in place of the core's own, until it runs.
    std::optional<std::map<uint8_t, uint32_t>> m_saved;
};

void Session::sendRaw(const char *data, size_t n)
{
    while (n > 0) {
        const ssize_t sent = ::send(m_fd, data, n, MSG_NOSIGNAL);
        if (sent <= 0)
            throw std::runtime_error("GDB went away");
        data += sent;
        n -= size_t(sent);
    }
}

void Session::send(const std::string &payload)
{
    const std::string out = rsp::frame(payload);
    sendRaw(out.data(), out.size());
}

Session::Input Session::receive(std::string &packet, int timeoutMs)
{
    for (;;) {
        // Anything before a packet is an acknowledgement, a break or noise.
        while (!m_buffer.empty() && m_buffer[0] != '$') {
            const char c = m_buffer[0];
            m_buffer.erase(0, 1);
            if (c == 3)
                return Input::Break;
        }
        const auto result = m_buffer.empty() ? rsp::Parse::Incomplete : rsp::unframe(m_buffer, packet);
        if (result != rsp::Parse::Incomplete) {
            if (m_ack)
                sendRaw(result == rsp::Parse::Packet ? "+" : "-", 1);
            if (result == rsp::Parse::Packet)
                return Input::Packet;
            continue;
        }
        if (m_buffer.size() > 1 << 20)
            return Input::Closed;
        pollfd p{m_fd, POLLIN, 0};
        if (poll(&p, 1, timeoutMs) <= 0)
            return Input::Nothing;
        char data[4096];
        const ssize_t n = recv(m_fd, data, sizeof data, 0);
        if (n <= 0)
            return Input::Closed;
        m_buffer.append(data, size_t(n));
    }
}

std::string Session::stopReply()
{
    std::string reply;
    core([&](Memory &, RunControl &c) {
        uint32_t address = 0;
        switch (c.reason(&address)) {
        case Reason::Request: reply = "T02thread:1;"; break; // SIGINT
        case Reason::Fault: reply = "T0bthread:1;"; break;   // SIGSEGV
        case Reason::Watchpoint: {
            char text[40];
            std::snprintf(text, sizeof text, "T05watch:%x;thread:1;", address);
            reply = text;
            break;
        }
        default: reply = "T05thread:1;"; break;              // SIGTRAP
        }
    });
    return reply;
}

std::string Session::readRegisters(size_t first, size_t count)
{
    std::string out;
    core([&](Memory &, RunControl &c) {
        needHalt(c);
        std::vector<uint8_t> numbers;
        for (size_t i = first; i < first + count; i++) {
            const Reg &r = m_regs.at(i);
            numbers.push_back(r.number);
            if (r.bits == 64)
                numbers.push_back(uint8_t(r.number + 1));
        }
        std::vector<uint32_t> values;
        if (m_saved)
            for (const uint8_t n : numbers)
                values.push_back((*m_saved)[n]); // 0 for those that were not saved
        else
            values = c.readRegisters(numbers);
        const uint32_t *value = values.data();
        for (size_t i = first; i < first + count; i++) {
            const Reg &r = m_regs[i];
            uint32_t v[2] = {*value++ >> r.shift, 0};
            if (r.bits == 64)
                v[1] = *value++;
            out += hex({reinterpret_cast<const uint8_t *>(v), size_t(r.bits / 8)});
        }
    });
    return out;
}

void Session::writeRegisters(size_t first, const std::vector<uint8_t> &data)
{
    core([&](Memory &, RunControl &c) {
        needHalt(c);
        if (m_saved)
            throw std::runtime_error("these are not the core's registers");
        size_t at = 0;
        for (size_t i = first; at < data.size(); i++) {
            const Reg &r = m_regs.at(i);
            uint32_t v[2] = {};
            if (at + r.bits / 8 > data.size())
                throw std::runtime_error("short register write");
            std::memcpy(v, &data[at], r.bits / 8);
            at += r.bits / 8;
            if (r.bits == 8) // one of four packed together
                v[0] = (c.readRegister(r.number) & ~(0xFFu << r.shift)) | v[0] << r.shift;
            c.writeRegister(r.number, v[0]);
            if (r.bits == 64)
                c.writeRegister(uint8_t(r.number + 1), v[1]);
        }
    });
}

// Z and z: set and clear. Software breakpoints get hardware ones, which work anywhere.
std::string Session::point(std::string_view p)
{
    const bool set = p[0] == 'Z';
    const char type = p.at(1);
    p.remove_prefix(3);
    const uint32_t address = number(p), size = number(p);
    if (type < '0' || type > '4')
        return "";
    core([&](Memory &, RunControl &c) {
        if (type <= '1')
            return set ? c.setBreakpoint(address) : c.clearBreakpoint(address);
        const auto access = type == '2' ? RunControl::Access::Write : type == '3' ? RunControl::Access::Read
                                                                                 : RunControl::Access::Any;
        set ? c.setWatchpoint(address, size, access) : c.clearWatchpoint(address, size, access);
    });
    return "OK";
}

std::string Session::monitor(const std::string &command)
{
    std::string text;
    // GDB has to be told to forget the registers after either of these.
    if (command == "registers live") {
        m_saved.reset();
    } else if (command.starts_with("registers at ")) {
        std::string_view rest = std::string_view(command).substr(13);
        const uint32_t pointer = number(rest);
        core([&](Memory &m, RunControl &c) {
            needHalt(c);
            m_saved = readSavedRegisters(m, m.read32(pointer));
        });
        if (!m_saved)
            throw std::runtime_error("no saved registers there");
    } else if (command == "halt") {
        core([](Memory &, RunControl &c) { c.halt(); });
    } else if (command == "reset" || command == "reset halt") {
        // GDB takes the target to be halted after any monitor command.
        m_saved.reset();
        core([](Memory &, RunControl &c) { c.reset(true); });
        text = "Reset, and halted at the first instruction.\n";
    } else {
        text = "Commands: halt, reset, registers at ADDRESS (of a saved stack pointer), registers live\n";
    }
    return text.empty() ? "OK" : hex(text);
}

void Session::go(bool step)
{
    // While GDB checks a breakpoint's condition, the core halts and runs in quick succession.
    // An interrupt that came in between the two counts for the next run.
    const auto asked = std::exchange(m_interrupted, {});
    if (std::chrono::steady_clock::now() - asked < std::chrono::milliseconds(500)) {
        send("T02thread:1;");
        return;
    }
    m_saved.reset();
    core([&](Memory &, RunControl &c) { step ? c.step() : c.resume(); });
    m_running = m_fresh = true; // a step has already ended, and is reported like any other halt
}

std::string Session::handle(std::string_view p)
{
    const auto is = [&](std::string_view prefix) { return p.starts_with(prefix); };
    if (p.empty())
        return "";
    if (is("qSupported"))
        return "PacketSize=1000;qXfer:features:read+;QStartNoAckMode+;vContSupported+";
    if (p == "QStartNoAckMode") {
        send("OK");
        m_ack = false;
        return kNoReply; // answered already
    }
    if (is("qXfer:features:read:target.xml:")) {
        p.remove_prefix(p.rfind(':') + 1);
        const uint32_t offset = number(p), length = number(p);
        const std::string xml = targetXml(m_regs);
        if (offset >= xml.size())
            return "l";
        return (offset + length >= xml.size() ? "l" : "m") + xml.substr(offset, length);
    }
    if (is("qRcmd,")) {
        const auto text = unhex(p.substr(6));
        return monitor(std::string(text.begin(), text.end()));
    }
    if (p == "qAttached")
        return "1";
    if (p == "qC")
        return "QC1";
    if (p == "qfThreadInfo")
        return "m1";
    if (p == "qsThreadInfo")
        return "l";
    if (p == "vCont?")
        return "vCont;c;C;s;S";
    if (is("vCont;")) {
        go(p.at(6) == 's' || p.at(6) == 'S');
        return kNoReply;
    }
    switch (p[0]) {
    case '?': return stopReply();
    case 'H':
    case 'T': return "OK";
    case 'g': return readRegisters(0, m_regs.size());
    case 'G': writeRegisters(0, unhex(p.substr(1))); return "OK";
    case 'p': {
        p.remove_prefix(1);
        const uint32_t i = number(p);
        return i < m_regs.size() ? readRegisters(i, 1) : "E01";
    }
    case 'P': {
        p.remove_prefix(1);
        const uint32_t i = number(p);
        if (i >= m_regs.size())
            return "E01";
        writeRegisters(i, unhex(p));
        return "OK";
    }
    case 'm': {
        p.remove_prefix(1);
        const uint32_t address = number(p), length = std::min<uint32_t>(number(p), 0x7F0);
        std::vector<uint8_t> data;
        core([&](Memory &m, RunControl &) { data = m.readBytes(address, length); });
        return hex(data);
    }
    case 'M':
    case 'X': {
        const bool binary = p[0] == 'X';
        const size_t colon = p.find(':');
        if (colon == std::string_view::npos)
            return "E01";
        std::string_view head = p.substr(1, colon - 1), body = p.substr(colon + 1);
        const uint32_t address = number(head), length = number(head);
        const auto data = binary ? std::vector<uint8_t>(body.begin(), body.end()) : unhex(body);
        if (data.size() != length)
            return "E01";
        core([&](Memory &m, RunControl &) { m.writeBytes(address, data); });
        return "OK";
    }
    case 'Z':
    case 'z': return point(p);
    case 'c': go(false); return kNoReply;
    case 's': go(true); return kNoReply;
    case 'D':
        core([](Memory &, RunControl &c) { c.detach(); });
        m_done = true;
        return "OK";
    case 'k': m_done = true; return kNoReply;
    default: return ""; // "not supported"
    }
}

void Session::run(const std::atomic<bool> &stop)
{
    // GDB 17.2 crashes if the connection closes while the core runs, so tell it that the
    // program has ended.
    const auto goodbye = [this] {
        try {
            if (std::exchange(m_running, false))
                send("W00");
        } catch (const std::exception &) { // gone already
        }
    };
    try {
        loop(stop);
    } catch (const std::exception &) {
        goodbye();
        throw;
    }
    goodbye();
}

void Session::loop(const std::atomic<bool> &stop)
{
    // GDB expects a halted target from the start.
    core([&](Memory &, RunControl &c) {
        c.halt();
        c.catchFaults(true);
        m_regs = registers(c.hasFpu());
    });
    while (!stop && !m_done) {
        std::string packet;
        const Input input = receive(packet, m_running ? 10 : 100);
        if (input == Input::Closed)
            break;
        if (m_sampler.status().state != LiveSampler::State::Running) {
            m_running |= input == Input::Packet; // it waits for an answer
            return; // the connection was stopped in the window
        }
        if (input == Input::Break) {
            if (m_running)
                core([](Memory &, RunControl &c) { c.halt(); });
            else
                m_interrupted = std::chrono::steady_clock::now();
        }
        if (input == Input::Packet) {
            std::string reply;
            try {
                reply = handle(packet);
            } catch (const std::exception &) {
                reply = "E01";
            }
            if (reply != kNoReply)
                send(reply);
        }
        if (m_running) {
            // The first time, make sure that the sampler has noticed the core running. After
            // that its status will do, and costs no sampling time.
            bool halted = m_sampler.status().core == State::Halted;
            if (std::exchange(m_fresh, false))
                core([&](Memory &, RunControl &c) { halted = c.state() == State::Halted; });
            if (halted) {
                m_running = false;
                send(stopReply());
            }
        }
    }
    if (!m_done || m_running) // closed without detaching
        core([](Memory &, RunControl &c) { c.detach(); });
}

} // namespace

GdbServer::GdbServer(LiveSampler &sampler, uint16_t port) : m_sampler(sampler)
{
    m_listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const int on = 1;
    setsockopt(m_listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // this computer only
    address.sin_port = htons(port);
    socklen_t size = sizeof address;
    if (m_listener < 0 || bind(m_listener, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 ||
        listen(m_listener, 1) != 0 || getsockname(m_listener, reinterpret_cast<sockaddr *>(&address), &size) != 0) {
        const std::string why = std::strerror(errno);
        if (m_listener >= 0)
            close(m_listener);
        throw std::runtime_error("cannot listen on port " + std::to_string(port) + ": " + why);
    }
    m_port = ntohs(address.sin_port);
    m_thread = std::thread([this] { run(); });
}

GdbServer::~GdbServer()
{
    m_stop = true;
    m_thread.join();
    close(m_listener);
}

void GdbServer::run()
{
    while (!m_stop) {
        pollfd p{m_listener, POLLIN, 0};
        if (poll(&p, 1, 100) <= 0)
            continue;
        const int client = accept4(m_listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (client < 0)
            continue;
        const int on = 1;
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        m_connected = true;
        try {
            Session(m_sampler, client).run(m_stop);
        } catch (const std::exception &) { // no target, or GDB vanished
            try {
                m_sampler.call([](Memory &, RunControl &c) { c.detach(); });
            } catch (const std::exception &) {
            }
        }
        m_connected = false;
        close(client);
    }
}

} // namespace probe
