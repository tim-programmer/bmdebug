#include "probe/gdb_remote.h"
#include "probe/log.h"
#include "probe/pause.h"
#include "probe/rsp.h"
#include "probe/tcp_socket.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <utility>

namespace probe {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t CPUID = 0xE000ED00, AIRCR = 0xE000ED0C, DHCSR = 0xE000EDF0, CYCCNT = 0xE0001004;

std::string text(const char *format, auto... args)
{
    char s[120];
    std::snprintf(s, sizeof s, format, args...);
    return s;
}

void checkWritten(const std::string &reply, uint32_t address)
{
    if (reply.empty()) // it does not know the request
        throw probe::ReadOnly("this GDB server does not write to memory. NXP LinkServer is like that when started with --attach");
    if (reply != "OK")
        throw std::runtime_error(text("the GDB server could not write to 0x%08x", address));
}

// Reading a little more than asked is harmless in RAM, but not among peripherals.
bool isRam(uint32_t address) { return address >= 0x20000000 && address < 0x40000000; }

} // namespace

class GdbRemote::Socket {
public:
    Socket(const std::string &host, uint16_t port)
    {
        try {
            m_socket = TcpSocket::connect(host, port, 3000);
        } catch (const std::exception &e) {
            throw std::runtime_error("no GDB server at " + host + ":" + std::to_string(port) + " (" + e.what() + ")");
        }
    }

    void send(std::string_view data) { m_socket.send(data, 3000); }

    // Without no-ack mode, waits for the server to confirm. Some servers cannot take a
    // second packet before that.
    void sendPacket(const std::string &payload)
    {
        const std::string framed = rsp::frame(payload);
        note('>', payload);
        send(framed);
        const auto end = Clock::now() + std::chrono::milliseconds(1000);
        while (!noAck && Clock::now() < end) {
            if (m_buffer.empty()) {
                fill(20);
            } else if (m_buffer[0] == '$') { // it has moved on to answering
                return;
            } else {
                const char c = m_buffer[0];
                m_buffer.erase(0, 1);
                if (c == '+')
                    return;
                if (c == '-')
                    send(framed);
            }
        }
    }

    // The next packet, or nothing after `timeoutMs`.
    std::optional<std::string> receive(int timeoutMs)
    {
        const auto end = Clock::now() + std::chrono::milliseconds(timeoutMs);
        for (;;) {
            m_buffer.erase(0, std::min(m_buffer.find('$'), m_buffer.size())); // acknowledgements
            std::string payload;
            if (!m_buffer.empty()) {
                const auto result = rsp::unframe(m_buffer, payload);
                if (result != rsp::Parse::Incomplete) {
                    if (!noAck)
                        send(result == rsp::Parse::Packet ? "+" : "-");
                    note('<', payload);
                    if (result == rsp::Parse::Packet)
                        return payload;
                    continue;
                }
            }
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
            if (!fill(int(std::max<int64_t>(left, 0))))
                return std::nullopt;
        }
    }

    // Keeps the start of the latest packets.
    void note(char way, std::string_view payload)
    {
        std::string s(1, way);
        for (const char c : payload.substr(0, 40))
            s += c >= ' ' && c < 127 ? c : '.';
        if (payload.size() > 40)
            s += "… (" + std::to_string(payload.size()) + ")";
        latest.push_back(std::move(s));
        if (latest.size() > 24)
            latest.pop_front();
    }

    std::deque<std::string> latest;
    bool noAck = false;
    int stale = 0; // replies still to come for requests that were given up on

private:
    // Waits for more data. Returns false if none came in time.
    bool fill(int timeoutMs)
    {
        char data[16384];
        const auto some = m_socket.receive(data, sizeof data, timeoutMs);
        m_buffer.append(some.value_or(std::string_view()));
        return some.has_value();
    }

    TcpSocket m_socket;
    std::string m_buffer;
};

GdbRemote::GdbRemote(const std::string &host, uint16_t port)
    : m_host(host), m_name("GDB server " + host + ":" + std::to_string(port)), m_port(port)
{
    m_control = open();
    readDescription();
    const auto answersWhileRunning = [&] {
        resume();
        Socket &s = reader();
        s.sendPacket(text("m%x,4", CPUID));
        const auto end = Clock::now() + std::chrono::milliseconds(700);
        while (Clock::now() < end) {
            const auto reply = s.receive(50);
            if (reply && !isStop(*reply))
                return reply->size() == 8;
        }
        s.stale++;
        return false;
    };
    m_live = answersWhileRunning();
    if (m_live)
        return;
    // Some servers, pyOCD among them, leave a connection waiting until the core stops, but
    // serve others meanwhile. Open both before closing the first, or the server may quit.
    std::unique_ptr<Socket> control, second;
    try {
        control = open();
        second = open();
    } catch (const std::exception &) { // only one at a time, so there are no live reads
        if (m_running)
            return;
        resume();
        return;
    }
    m_control = std::move(control);
    m_second = std::move(second);
    m_live = answersWhileRunning();
}

GdbRemote::~GdbRemote() = default;

// Connects and shakes hands. The core is halted afterwards, by the rules of the protocol.
std::unique_ptr<GdbRemote::Socket> GdbRemote::open()
{
    auto s = std::make_unique<Socket>(m_host, m_port);
    s->send("+");
    const std::string features = ask(*s, "qSupported:swbreak+;hwbreak+;vContSupported+;xmlRegisters=arm");
    if (const size_t at = features.find("PacketSize="); at != std::string::npos)
        m_packetSize = std::clamp<size_t>(std::strtoul(&features[at + 11], nullptr, 16), 64, 16384);
    // It says outright that it has no map of the flash. Others leave that out, or have one.
    m_segger = features.find("qXfer:memory-map:read-") != std::string::npos;
    if (features.find("QStartNoAckMode+") != std::string::npos && ask(*s, "QStartNoAckMode") == "OK")
        s->noAck = true;
    s->sendPacket("?");
    m_running = true;
    for (int i = 0; m_running; i++) {
        const auto reply = s->receive(3000);
        if (!reply || i == 10)
            throw std::runtime_error("the GDB server does not say whether the target is halted");
        isStop(*reply);
    }
    m_asked = Reason::Request;
    m_told = false; // it runs with some, but they have to be told to let it run all the same
    return s;
}

bool GdbRemote::isStop(const std::string &r)
{
    if (r.size() > 1 && r[0] == 'O' && r != "OK")
        return true; // console output: not a stop, but not an answer either
    if (r.empty() || (r[0] != 'T' && r[0] != 'S' && r[0] != 'W' && r[0] != 'X'))
        return false;
    if (r[0] == 'W' || r[0] == 'X')
        throw std::runtime_error("the GDB server ended the session");
    m_stop = r;
    m_running = false;
    m_told = true;
    return true;
}

int GdbRemote::patience(int timeoutMs) const
{
    return m_putOff ? std::max(timeoutMs, patienceMs + int(m_putOff / 4)) : timeoutMs;
}

std::string GdbRemote::ask(Socket &s, const std::string &packet, int timeoutMs)
{
    timeoutMs = patience(timeoutMs);
    s.sendPacket(packet);
    for (;;) {
        const auto reply = s.receive(timeoutMs);
        if (!reply) {
            s.stale++; // or a late answer would pass for that to the next request
            throw ServerSilent("the GDB server did not answer for " + std::to_string((timeoutMs + 500) / 1000) + " s");
        }
        if (isStop(*reply))
            continue;
        if (s.stale > 0) {
            s.stale--;
            continue;
        }
        return *reply;
    }
}

std::vector<std::string> GdbRemote::askAll(Socket &s, const std::vector<std::string> &packets)
{
    const size_t ahead = s.noAck ? 16 : 1;
    std::vector<std::string> replies;
    for (size_t sent = 0; replies.size() < packets.size();) {
        std::string out;
        // Refill once half of them are answered, so that several go out together.
        if (sent - replies.size() <= ahead / 2) {
            for (; sent < packets.size() && sent - replies.size() < ahead; sent++)
                if (s.noAck) {
                    s.note('>', packets[sent]);
                    out += rsp::frame(packets[sent]);
                } else {
                    s.sendPacket(packets[sent]);
                }
        }
        if (!out.empty())
            s.send(out);
        const int timeoutMs = patience(3000);
        const auto reply = s.receive(timeoutMs);
        if (!reply) {
            s.stale += int(sent - replies.size());
            throw ServerSilent("the GDB server did not answer for " + std::to_string((timeoutMs + 500) / 1000) + " s");
        }
        if (isStop(*reply))
            continue;
        if (s.stale > 0)
            s.stale--;
        else
            replies.push_back(*reply);
    }
    return replies;
}

std::vector<uint32_t> GdbRemote::batch(std::span<const Op> ops)
{
    const uint32_t most = uint32_t((m_packetSize - 32) / 2) & ~3u;
    struct Block { uint32_t address, bytes; size_t packet; };
    struct Part { size_t block; uint32_t offset, bytes; };
    std::vector<std::string> packets;
    std::vector<Block> blocks;
    std::vector<Part> parts;
    bool mergeable = false;
    // One request takes SEGGER's as long as some 140 to 200 bytes more, over a J-Link V10.
    const uint32_t gap = m_segger ? 128 : 64;
    for (const Op &op : ops) {
        if (op.address & 3)
            throw std::invalid_argument("addresses must be 32-bit aligned");
        if (op.write) {
            packets.push_back(text("M%x,4:", op.address) +
                              rsp::hex({reinterpret_cast<const uint8_t *>(&op.value), 4}));
            mergeable = false;
            continue;
        }
        uint32_t address = op.address;
        for (uint32_t left = 4 * op.words; left > 0;) {
            if (mergeable) { // one longer read beats two round trips
                Block &b = blocks.back();
                const uint32_t end = b.address + b.bytes;
                if (address >= end && (address == end || (address - end <= gap && isRam(b.address) && isRam(address))) &&
                    address + 4 - b.address <= most) {
                    const uint32_t n = std::min(left, most - (address - b.address));
                    b.bytes = address + n - b.address;
                    parts.push_back({blocks.size() - 1, address - b.address, n});
                    address += n;
                    left -= n;
                    continue;
                }
            }
            const uint32_t n = std::min(left, most);
            blocks.push_back({address, n, packets.size()});
            packets.emplace_back();
            parts.push_back({blocks.size() - 1, 0, n});
            mergeable = true;
            address += n;
            left -= n;
        }
    }
    for (Block &b : blocks) {
        if (m_segger && b.address == CYCCNT && b.bytes == 4) // for just this it repeats an old value
            b.bytes = 8;
        packets[b.packet] = text("m%x,%x", b.address, b.bytes);
    }
    const auto replies = askAll(reader(), packets);

    std::vector<Bytes> data;
    for (const Block &b : blocks) {
        const std::string &r = replies[b.packet];
        if (r.size() != 2 * size_t(b.bytes))
            throw std::runtime_error(text("the GDB server could not read 0x%08x", b.address));
        data.push_back(rsp::unhex(r));
    }
    for (size_t i = 0; i < packets.size(); i++)
        if (packets[i][0] == 'M')
            checkWritten(replies[i], uint32_t(std::strtoul(&packets[i][1], nullptr, 16)));
    std::vector<uint32_t> out;
    for (const Part &p : parts) {
        const size_t at = out.size();
        out.resize(at + p.bytes / 4);
        std::memcpy(&out[at], &data[p.block][p.offset], p.bytes);
    }
    return out;
}

void GdbRemote::repeat(std::span<const uint32_t> addrs,
                       const std::function<bool(std::span<const uint32_t>)> &onSamples, bool prompt, Errands *errands)
{
    constexpr size_t kErrand = 32, kMost = 256; // transfers: here a round trip costs far more than its length
    std::vector<Op> ops; // a few samples at a time, to keep the server busy
    for (int i = 0; i < (prompt ? 1 : 4); i++)
        for (const uint32_t a : addrs)
            ops.push_back({a});
    while (onSamples(batch(ops))) {
        const auto words = errands ? errands->next(kErrand, kMost) : std::vector<uint32_t>();
        if (words.empty())
            continue;
        std::vector<Op> extra;
        for (const uint32_t a : words)
            extra.push_back({a});
        std::vector<uint32_t> values;
        try {
            values = batch(extra);
        } catch (const std::exception &) {
            batch(ops); // throws if it is the connection that failed
            errands->failed();
            continue;
        }
        errands->done(values);
    }
}

Bytes GdbRemote::readBytes(uint32_t addr, uint32_t size)
{
    std::vector<std::string> packets;
    const uint32_t most = uint32_t((m_packetSize - 32) / 2) & ~3u;
    for (uint32_t at = 0; at < size; at += most)
        packets.push_back(text("m%x,%x", addr + at, std::min(most, size - at)));
    Bytes out;
    for (const auto &r : askAll(reader(), packets)) {
        const Bytes part = r.size() % 2 ? Bytes() : rsp::unhex(r); // errors are "Exx"
        const size_t wanted = std::min<size_t>(most, size - out.size());
        out.insert(out.end(), part.begin(), part.end());
        // A server may send less than it was asked for.
        for (size_t got = part.size(); got < wanted && got > 0;) {
            const std::string more = ask(reader(), text("m%zx,%zx", size_t(addr) + out.size(), wanted - got));
            const Bytes rest = more.size() % 2 ? Bytes() : rsp::unhex(more);
            if (rest.empty() || rest.size() > wanted - got)
                break;
            out.insert(out.end(), rest.begin(), rest.end());
            got += rest.size();
        }
    }
    if (out.size() != size)
        throw std::runtime_error(text("the GDB server could not read 0x%08x", addr));
    return out;
}

void GdbRemote::writeBytes(uint32_t addr, std::span<const uint8_t> data)
{
    std::vector<std::string> packets;
    const size_t most = (m_packetSize - 32) / 2;
    for (size_t at = 0; at < data.size(); at += most) {
        const auto part = data.subspan(at, std::min(most, data.size() - at));
        packets.push_back(text("M%x,%zx:", addr + uint32_t(at), part.size()) + rsp::hex(part));
    }
    for (const auto &r : askAll(reader(), packets))
        checkWritten(r, addr);
}

void GdbRemote::write32(uint32_t addr, uint32_t value)
{
    writeBytes(addr, {reinterpret_cast<const uint8_t *>(&value), 4});
}

RunControl::State GdbRemote::state()
{
    while (m_running) {
        const auto news = m_control->receive(0);
        if (!news)
            break;
        if (!isStop(*news)) {
            m_control->stale -= m_control->stale > 0;
        }
    }
    if (!m_running && std::exchange(m_told, false) && reallyHalted() == false) {
        logProblem("The GDB server says that the core stopped (" + m_stop + "), but it runs");
        explain();
        m_running = true;
    }
    return m_running ? State::Running : State::Halted;
}

void GdbRemote::explain()
{
    std::string all;
    for (const auto *s : {m_control.get(), m_second.get()})
        if (s) {
            for (const std::string &p : s->latest)
                all += (all.empty() ? "" : "  ") + p;
            if (s == m_control.get() && m_second)
                all += "  | second connection:";
        }
    log("Latest packets of the GDB server: " + all);
}

std::optional<bool> GdbRemote::reallyHalted()
{
    try {
        const std::string r = ask(*m_control, text("m%x,4", DHCSR), 1000);
        if (r.size() != 8)
            return std::nullopt;
        const Bytes b = rsp::unhex(r);
        if (!(b[0] & 1)) // there is no debugger, by this, so it is not the real register
            return std::nullopt;
        return (b[2] & 2) != 0;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

// Servers may take the core for halted while it runs, such as SEGGER's with -nohalt, or after a
// reset. The program would then go on underneath what we do.
void GdbRemote::makeSureHalted()
{
    if (reallyHalted() != false)
        return;
    logProblem("The GDB server takes the core for halted, but it runs. Halting it");
    explain();
    ask(*m_control, "qRcmd," + rsp::hex(std::string("halt")), 3000);
    if (reallyHalted() != false)
        return;
    ask(*m_control, text("M%x,4:", DHCSR) + "03005fa0"); // C_HALT, with the key
    if (reallyHalted() == false)
        throw std::runtime_error("the GDB server says that the core is halted, but it runs and cannot be halted");
}

RunControl::Reason GdbRemote::reason(uint32_t *address)
{
    for (const char *key : {"watch:", "rwatch:", "awatch:"})
        if (const size_t at = m_stop.find(key); at != std::string::npos) {
            if (address)
                *address = uint32_t(std::strtoul(&m_stop[at + std::strlen(key)], nullptr, 16));
            return Reason::Watchpoint;
        }
    if (m_asked)
        return *m_asked;
    const unsigned long signal = std::strtoul(m_stop.substr(1, 2).c_str(), nullptr, 16);
    // pyOCD does not say when it was a watchpoint.
    if (signal == 5 && !m_watchpoints.empty() && !m_breakpoints.contains(readRegister(15) & ~1u)) {
        if (address)
            *address = m_watchpoints.size() == 1 ? uint32_t(std::strtoul(&m_watchpoints[0][2], nullptr, 16)) : 0;
        return Reason::Watchpoint;
    }
    return signal == 2 ? Reason::Request : signal == 5 ? Reason::Breakpoint : Reason::Fault;
}

void GdbRemote::waitForStop(const char *what)
{
    const auto end = Clock::now() + std::chrono::milliseconds(patience(3000));
    while (m_running) {
        if (Clock::now() > end)
            throw std::runtime_error(std::string("the core did not halt ") + what);
        if (const auto r = m_control->receive(100); r && !isStop(*r) && m_control->stale > 0)
            m_control->stale--;
    }
    // By now a request that was given up on is either answered or lost.
    if (m_control->stale > 0) {
        while (m_control->receive(200)) { }
        m_control->stale = 0;
    }
}

void GdbRemote::halt()
{
    if (state() == State::Halted)
        return makeSureHalted();
    m_control->note('>', "(interrupt)");
    m_control->send("\x03");
    m_asked = Reason::Request;
    try {
        waitForStop("on request");
    } catch (const std::exception &) { // it may take the core for halted already
        m_running = false;
        if (reallyHalted() == std::nullopt) {
            m_running = true;
            throw;
        }
    }
    makeSureHalted();
}

void GdbRemote::step()
{
    if (state() != State::Halted)
        throw std::runtime_error("the core is running");
    m_control->sendPacket("s");
    m_running = true;
    m_asked = Reason::Step;
    waitForStop("after a step");
}

void GdbRemote::resume()
{
    if (state() != State::Halted)
        return;
    // Servers differ in whether they step off a breakpoint by themselves.
    if (!m_breakpoints.empty()) {
        const uint32_t pc = readRegister(15) & ~1u;
        if (m_breakpoints.contains(pc)) {
            clearBreakpoint(pc);
            step();
            setBreakpoint(pc);
        }
    }
    m_control->sendPacket("c");
    m_running = true;
    m_asked.reset();
}

// NXP's server can only reset after it has loaded a program itself. Then the chip has to, by its own register. The
// server does not notice: it would go on with the registers from before, and if the core runs meanwhile, it loses
// track of it. So this is done while it is halted, and up to a breakpoint.
void GdbRemote::resetByChip(bool stop)
{
    const bool ours = !m_breakpoints.contains(m_entry);
    if (!m_entry || isRam(m_entry))
        throw std::runtime_error("the GDB server has no working reset command");
    if (ours)
        setBreakpoint(m_entry);
    bool there = false;
    try {
        write32(AIRCR, 0x05FA0004);
        m_chipReset = true;
        log("The GDB server has no working reset command, so the chip was told to reset itself");
        pauseFor(std::chrono::milliseconds(50)); // some boot ROMs keep the debugger out at first
        m_control->sendPacket("c");
        m_running = true;
        const auto end = Clock::now() + std::chrono::seconds(1);
        while (state() == State::Running && Clock::now() < end)
            pauseFor(std::chrono::milliseconds(2));
        there = !m_running;
        halt();
    } catch (const std::exception &) {
        if (ours)
            clearBreakpoint(m_entry);
        throw;
    }
    if (ours)
        clearBreakpoint(m_entry);
    if (!there)
        throw std::runtime_error("the chip was reset, but did not get to the start of the program");
    m_asked = Reason::Request;
    if (!stop)
        resume();
}

void GdbRemote::resetByServer()
{
    struct Only {
        bool &on;
        explicit Only(bool &b) : on(b) { on = true; }
        ~Only() { on = false; }
    } only(m_byServer);
    reset(true);
}

void GdbRemote::reset(bool stop)
{
    m_resets++;
    struct Settled { // after this, there is nothing put off any more
        size_t &bytes;
        ~Settled() { bytes = 0; }
    } settled{m_putOff};
    halt();
    // The server may only get hold of the core after a boot ROM, when the program already runs. Or it
    // stops in there, with the chip not set up yet. A breakpoint on the program helps with both.
    bool guard = stop && m_entry && !isRam(m_entry) && !m_breakpoints.contains(m_entry);
    try {
        if (guard)
            setBreakpoint(m_entry);
    } catch (const std::exception &) { // none left
        guard = false;
    }
    const auto done = [&] {
        if (std::exchange(guard, false))
            clearBreakpoint(m_entry);
    };
    const auto works = [&](const std::string &command) {
        const std::string reply = ask(*m_control, "qRcmd," + rsp::hex(command), 10000);
        if (reply.empty() || reply[0] == 'E')
            return false;
        // NXP's says what went wrong as if that were the output.
        const Bytes output = reply == "OK" || reply.size() % 2 ? Bytes() : rsp::unhex(reply);
        return std::string(output.begin(), output.end()).find("ailed") == std::string::npos;
    };
    const auto settle = [&] {
        m_running = false;
        const auto last = Clock::now() + std::chrono::seconds(1);
        while (reallyHalted() == false && Clock::now() < last)
            pauseFor(std::chrono::milliseconds(5));
        makeSureHalted();
    };
    // SEGGER's takes what follows "reset" for the kind of reset, and halts without being told.
    const bool plain = m_segger && works("reset");
    if (!plain && !works("reset halt") && !works("reset")) {
        done();
        if (m_byServer)
            throw std::runtime_error("the GDB server has no working reset command");
        resetByChip(stop);
        return;
    }
    if (plain)
        settle();
    m_running = false;
    makeSureHalted();
    if (guard && (readRegister(15) & ~1u) != m_entry) {
        resume();
        const auto end = Clock::now() + std::chrono::seconds(1);
        while (state() == State::Running && Clock::now() < end)
            pauseFor(std::chrono::milliseconds(2));
        halt();
        // Nor did it get there by itself, so perhaps there was no reset at all. With a plain one the
        // breakpoint stops it.
        if ((readRegister(15) & ~1u) != m_entry && works("reset")) {
            settle();
            const uint32_t pc = readRegister(15) & ~1u;
            log(text("The server's \"reset halt\" did not take the core to 0x%08x. After \"reset\" it is at 0x%08x", m_entry, pc));
        }
    }
    done();
    m_asked = Reason::Request;
    if (!stop)
        resume();
}

std::string GdbRemote::transfer(const std::string &what)
{
    std::string xml;
    const size_t piece = std::min<size_t>(m_packetSize - 8, 4000);
    for (int i = 0; i < 200; i++) {
        const std::string r = ask(*m_control, "qXfer:" + what + text(":%zx,%zx", xml.size(), piece));
        if (r.empty() || (r[0] != 'm' && r[0] != 'l'))
            break;
        xml += r.substr(1);
        if (r[0] == 'l')
            break;
    }
    return xml;
}

// Finds out what the server numbers its registers.
void GdbRemote::readDescription()
{
    const std::string xml = transfer("features:read:target.xml");
    unsigned next = 0;
    for (size_t at = xml.find("<reg "); at != std::string::npos; at = xml.find("<reg ", at + 1)) {
        const std::string tag = xml.substr(at, xml.find('>', at) - at);
        const auto attribute = [&](const std::string &name) -> std::string {
            const size_t start = tag.find(' ' + name + '=');
            if (start == std::string::npos)
                return {};
            const size_t open = start + name.size() + 2;
            return tag.substr(open + 1, tag.find(tag[open], open + 1) - open - 1);
        };
        if (const std::string number = attribute("regnum"); !number.empty())
            next = unsigned(std::strtoul(number.c_str(), nullptr, 0));
        const auto bits = unsigned(std::strtoul(attribute("bitsize").c_str(), nullptr, 0));
        std::string name = attribute("name");
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        m_layout[next] = (bits + 7) / 8;
        m_registers[name] = {next++, (bits + 7) / 8};
    }
    if (!m_registers.contains("pc") && !m_registers.contains("r15")) { // GDB's traditional layout
        for (unsigned i = 0; i < 16; i++)
            m_registers["r" + std::to_string(i)] = {i, 4};
        m_registers["xpsr"] = {25, 4};
    }
    const std::pair<const char *, const char *> aliases[] = {{"r13", "sp"}, {"r14", "lr"}, {"r15", "pc"}, {"cpsr", "xpsr"}};
    for (const auto &[other, usual] : aliases)
        if (m_registers.contains(other) && !m_registers.contains(usual))
            m_registers[usual] = m_registers[other];
}

Bytes GdbRemote::readNamed(const std::string &name)
{
    const auto r = m_registers.find(name);
    if (r == m_registers.end())
        throw std::runtime_error("the GDB server does not offer register " + name);
    if (const auto f = m_fetched.find(r->second.number); f != m_fetched.end())
        return f->second;
    std::string reply = ask(*m_control, text("p%x", r->second.number));
    if (reply.empty()) { // pyOCD 0.46.1, for one, only gives out all of them together
        size_t offset = 0;
        for (const auto &[other, info] : m_layout)
            offset += other < r->second.number ? 2 * size_t(info) : 0;
        reply = ask(*m_control, "g");
        reply = reply.substr(std::min(offset, reply.size()), 2 * size_t(r->second.bytes));
    }
    if (reply.size() != 2 * size_t(r->second.bytes))
        throw std::runtime_error("the GDB server could not read register " + name);
    return rsp::unhex(reply);
}

// All of them with one request, which is much quicker than one each. But servers differ in what they put into
// that, and in which order, so the first time each is compared with what it is by itself.
void GdbRemote::fetchRegisters()
{
    if (m_layout.empty() || (m_together && m_together->empty()))
        return;
    const std::string all = ask(*m_control, "g");
    std::map<unsigned, Bytes> found;
    size_t at = 0;
    for (const auto &[number, bytes] : m_layout) {
        const std::string one = all.substr(std::min(at, all.size()), 2 * size_t(bytes));
        at += 2 * size_t(bytes);
        if (one.size() == 2 * size_t(bytes) && one.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos)
            found.emplace(number, rsp::unhex(one));
    }
    if (!m_together) {
        m_together.emplace();
        for (const auto &[number, value] : found)
            if (const std::string one = ask(*m_control, text("p%x", number)); one.empty() || (one.size() == 2 * value.size() && rsp::unhex(one) == value))
                m_together->insert(number);
    }
    std::erase_if(found, [&](const auto &f) { return !m_together->contains(f.first); });
    m_fetched = std::move(found);
}

std::vector<uint32_t> GdbRemote::readRegisters(std::span<const uint8_t> numbers)
{
    struct Forget {
        std::map<unsigned, Bytes> &all;
        ~Forget() { all.clear(); }
    } forget{m_fetched};
    if (numbers.size() > 3)
        fetchRegisters();
    return RunControl::readRegisters(numbers);
}

void GdbRemote::writeNamed(const std::string &name, const Bytes &value)
{
    if (ask(*m_control, text("P%x=", m_registers.at(name).number) + rsp::hex(value)) != "OK")
        throw std::runtime_error("the GDB server could not write register " + name);
}

static const char *const kSpecial[] = {"primask", "basepri", "faultmask", "control"};

static std::string registerName(uint8_t n)
{
    static const char *const names[] = {"sp", "lr", "pc", "xpsr", "msp", "psp"};
    if (n < 13)
        return "r" + std::to_string(n);
    if (n < 19)
        return names[n - 13];
    return n == 33 ? "fpscr" : "s" + std::to_string(n - 64);
}

uint32_t GdbRemote::readRegister(uint8_t n)
{
    uint32_t value = 0;
    if (n == 20) { // four in one
        for (size_t i = 0; i < 4; i++)
            if (m_registers.contains(kSpecial[i]))
                value |= uint32_t(readNamed(kSpecial[i])[0]) << (8 * i);
        return value;
    }
    const std::string name = registerName(n);
    size_t offset = 0;
    Bytes data;
    if (n >= 64 && !m_registers.contains(name)) { // only as half of a D register
        data = readNamed("d" + std::to_string((n - 64) / 2));
        offset = n % 2 * 4;
    } else {
        data = readNamed(name);
    }
    std::memcpy(&value, &data.at(offset), std::min<size_t>(4, data.size() - offset));
    return value;
}

void GdbRemote::writeRegister(uint8_t n, uint32_t value)
{
    if (n == 20) {
        for (size_t i = 0; i < 4; i++)
            if (m_registers.contains(kSpecial[i])) {
                Bytes data(m_registers[kSpecial[i]].bytes);
                data[0] = uint8_t(value >> (8 * i));
                writeNamed(kSpecial[i], data);
            }
        return;
    }
    std::string name = registerName(n);
    size_t offset = 0;
    if (n >= 64 && !m_registers.contains(name)) {
        name = "d" + std::to_string((n - 64) / 2);
        offset = n % 2 * 4;
    }
    Bytes data = readNamed(name);
    std::memcpy(&data.at(offset), &value, std::min<size_t>(4, data.size() - offset));
    writeNamed(name, data);
}

std::vector<FlashServer::Region> GdbRemote::flashRegions()
{
    halt();
    const std::string xml = transfer("memory-map:read:");
    std::vector<Region> regions;
    for (size_t at = xml.find("<memory "); at != std::string::npos; at = xml.find("<memory ", at + 1)) {
        const size_t end = xml.find('>', at);
        if (end == std::string::npos)
            break;
        const auto number = [&](const std::string &s, const char *name) -> uint64_t { // in either kind of quotes
            const size_t start = s.find(std::string(name) + "=");
            return start == std::string::npos ? 0 : std::strtoull(&s[std::min(start + std::strlen(name) + 2, s.size())], nullptr, 0);
        };
        const std::string tag = xml.substr(at, end - at), inside = xml.substr(end, xml.find("</memory>", end) - end);
        if (tag.find("type=\"flash\"") == std::string::npos && tag.find("type='flash'") == std::string::npos)
            continue;
        uint64_t sector = 0;
        if (const size_t p = inside.find("blocksize"); p != std::string::npos && inside.find('>', p) != std::string::npos)
            sector = std::strtoull(&inside[inside.find('>', p) + 1], nullptr, 0);
        const uint64_t start = number(tag, "start"), size = number(tag, "length");
        if (size && sector && start % sector == 0 && size % sector == 0 && start + size <= uint64_t(1) << 32 && size < uint64_t(1) << 32)
            regions.push_back({uint32_t(start), uint32_t(size), uint32_t(sector)});
    }
    std::sort(regions.begin(), regions.end(), [](const Region &a, const Region &b) { return a.start < b.start; });
    // NXP's may erase the whole chip if something is written to address 0. Others do not know this.
    if (!regions.empty())
        ask(*m_control, "qRcmd," + rsp::hex(std::string("flash_load_option no_mass_at_0")));
    return regions;
}

static void expectOk(const std::string &reply, const std::string &what)
{
    if (reply != "OK")
        throw std::runtime_error("the GDB server could not " + what +
                                 (reply.empty() ? ": it does not know how" : reply[0] == 'E' ? " (" + reply + ")" : std::string()));
}

constexpr int kFlashTimeoutMs = 120'000; // for as much as a server does at a time

void GdbRemote::eraseFlash(uint32_t address, uint32_t size)
{
    if (m_chipReset) // it would write, but then fail at a reset of its own and quit
        throw std::runtime_error("this GDB server cannot program flash any more after a reset. Nothing was changed. Restart the server, connect again, and program first");
    if (m_segger) // it does that when needed
        return;
    expectOk(ask(*m_control, text("vFlashErase:%x,%x", address, size), kFlashTimeoutMs), text("erase the flash at 0x%08x", address));
}

void GdbRemote::writeFlash(uint32_t address, std::span<const uint8_t> data, const std::function<void(size_t)> &written)
{
    while (m_segger && !data.empty()) {
        const size_t n = std::min(data.size(), (m_packetSize - 32) / 2 & ~size_t(255));
        expectOk(ask(*m_control, text("M%x,%zx:", address, n) + rsp::hex(data.first(n)), kFlashTimeoutMs), text("write the flash at 0x%08x", address));
        m_putOff += n;
        address += uint32_t(n);
        data = data.subspan(n);
        written(n);
    }
    while (!data.empty()) {
        std::string packet = text("vFlashWrite:%x:", address);
        size_t n = 0;
        for (size_t length = packet.size() + 8; n < data.size(); n++) {
            const char c = char(data[n]);
            length += c == '$' || c == '#' || c == '}' || c == '*' ? 2 : 1; // as they are escaped
            if (length > m_packetSize)
                break;
            packet += c;
        }
        expectOk(ask(*m_control, packet, kFlashTimeoutMs), text("write the flash at 0x%08x", address));
        address += uint32_t(n);
        data = data.subspan(n);
        written(n);
    }
}

void GdbRemote::finishFlash()
{
    if (m_segger) {
        if (!m_putOff)
            return;
        // It gets to work at the next request, if not at the reset.
        log(text("The GDB server has it all, and may only be programming now. Waiting up to %d s for that", (patience(0) + 500) / 1000));
        const auto start = Clock::now();
        ask(*m_control, text("m%x,4", CPUID));
        log(text("It answered after %.1f s", std::chrono::duration<double>(Clock::now() - start).count()));
        return;
    }
    const std::string reply = ask(*m_control, "vFlashDone", kFlashTimeoutMs);
    // NXP's does this at every time but the first.
    expectOk(reply, std::string("program the flash") + (reply == "E22" ? ". Restarting the server may help" : ""));
}

void GdbRemote::point(char action, char type, uint32_t address, uint32_t size)
{
    const std::string r = ask(*m_control, text("%c%c,%x,%x", action, type, address, size));
    if (r != "OK" && action == 'Z')
        throw std::runtime_error(r.empty() ? "the GDB server does not support this kind of breakpoint"
                                           : "the GDB server could not set the breakpoint (are all in use?)");
}

void GdbRemote::setBreakpoint(uint32_t address)
{
    address &= ~1u;
    if (m_breakpoints.contains(address))
        return;
    point('Z', '1', address, 2);
    m_breakpoints[address] = true;
}

void GdbRemote::clearBreakpoint(uint32_t address)
{
    if (m_breakpoints.erase(address & ~1u))
        point('z', '1', address & ~1u, 2);
}

static std::string watch(uint32_t address, uint32_t size, RunControl::Access access)
{
    using Access = RunControl::Access;
    return text("%c,%x,%x", access == Access::Write ? '2' : access == Access::Read ? '3' : '4', address, size);
}

void GdbRemote::setWatchpoint(uint32_t address, uint32_t size, Access access)
{
    const std::string w = watch(address, size, access);
    point('Z', w[0], address, size);
    m_watchpoints.push_back(w);
}

void GdbRemote::clearWatchpoint(uint32_t address, uint32_t size, Access access)
{
    const std::string w = watch(address, size, access);
    if (std::erase(m_watchpoints, w))
        point('z', w[0], address, size);
}

void GdbRemote::leaveHalted()
{
    if (!m_breakpoints.empty() || !m_watchpoints.empty())
        halt(); // a running target may not take requests
    while (!m_breakpoints.empty())
        clearBreakpoint(m_breakpoints.begin()->first);
    for (const std::string &w : std::exchange(m_watchpoints, {}))
        ask(*m_control, "z" + w);
}

void GdbRemote::detach()
{
    leaveHalted();
    resume();
}

} // namespace probe
