#include "probe/gdb_server.h"
#include "probe/code_exits.h"
#include "probe/log.h"
#include "probe/rsp.h"
#include "probe/rtos.h"
#include "probe/saved_context.h"
#include "probe/watcher.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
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

std::vector<Reg> riscvRegisters()
{
    static const char *const names[] = {"zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2", "fp", "s1", "a0", "a1", "a2", "a3", "a4", "a5", "a6",
                                        "a7", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6", "pc"};
    std::vector<Reg> regs;
    for (uint8_t i = 0; i <= RunControl::kRiscvPc; i++)
        regs.push_back({names[i], i, 32, 0});
    using Csr = RunControl::Csr;
    for (const auto &[name, number] : {std::pair("mstatus", Csr::Mstatus), {"mcause", Csr::Mcause}, {"mepc", Csr::Mepc}, {"mtval", Csr::Mtval},
                                       {"mtvec", Csr::Mtvec}, {"mie", Csr::Mie}, {"mip", Csr::Mip}, {"mscratch", Csr::Mscratch}})
        regs.push_back({name, uint8_t(number), 32, 0});
    return regs;
}

std::string riscvXml(const std::vector<Reg> &regs)
{
    std::string xml = "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\"><target version=\"1.0\">"
                      "<architecture>riscv:rv32</architecture><feature name=\"org.gnu.gdb.riscv.cpu\">";
    for (size_t i = 0; i < regs.size(); i++) {
        const std::string name = regs[i].name;
        if (i == RunControl::kRiscvPc + 1u)
            xml += "</feature><feature name=\"org.gnu.gdb.riscv.csr\">";
        xml += "<reg name=\"" + name + "\" bitsize=\"32\"" + (name == "pc" || name == "ra" ? " type=\"code_ptr\"" : name == "sp" || name == "gp" || name == "tp" || name == "fp" ? " type=\"data_ptr\"" : "") + "/>";
    }
    return xml + "</feature></target>";
}

bool readable(Memory &m, uint32_t address)
{
    try {
        m.readBytes(address, 2);
        return true;
    } catch (const std::runtime_error &) {
        m.clearErrors();
        return false;
    }
}

std::string targetXml(const std::vector<Reg> &regs)
{
    if (regs.front().name == std::string("zero"))
        return riscvXml(regs);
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

std::string escaped(const std::string &text)
{
    std::string out;
    for (const char c : text)
        switch (c) {
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '&': out += "&amp;"; break;
        case '"': out += "&quot;"; break;
        default: out += uint8_t(c) < 0x20 || uint8_t(c) > 0x7E ? '?' : c;
        }
    return out;
}

std::string hexNumber(uint64_t v)
{
    char text[20];
    std::snprintf(text, sizeof text, "%llx", static_cast<unsigned long long>(v));
    return text;
}

struct FlashPart {
    uint64_t start, end;
    uint32_t sector;
};

// In ascending order, without overlaps, and each with sectors of one size.
std::vector<FlashPart> flashParts(const std::vector<FlashAlgorithm> &all)
{
    std::vector<FlashPart> parts, result;
    for (const auto &a : all)
        for (size_t i = 0; i < a.sectors.size(); i++) {
            const uint64_t end = i + 1 < a.sectors.size() ? std::min(a.sectors[i + 1].offset, a.size) : a.size;
            if (a.sectors[i].size && a.sectors[i].offset < end)
                parts.push_back({uint64_t(a.start) + a.sectors[i].offset, a.start + end, a.sectors[i].size});
        }
    std::stable_sort(parts.begin(), parts.end(), [](const auto &a, const auto &b) { return a.start < b.start; });
    for (const auto &p : parts)
        if (p.end <= uint64_t(1) << 32 && (result.empty() || p.start >= result.back().end))
            result.push_back(p);
    return result;
}

// GDB takes what is not in here for out of bounds, so the rest is all "ram".
std::string memoryMap(const std::vector<FlashPart> &parts)
{
    std::string xml = "<?xml version=\"1.0\"?><!DOCTYPE memory-map PUBLIC \"+//IDN gnu.org//DTD GDB Memory Map V1.0//EN\" "
                      "\"http://sourceware.org/gdb/gdb-memory-map.dtd\"><memory-map>";
    uint64_t at = 0;
    const auto ram = [&](uint64_t end) {
        if (at < end)
            xml += "<memory type=\"ram\" start=\"0x" + hexNumber(at) + "\" length=\"0x" + hexNumber(end - at) + "\"/>";
    };
    for (const auto &p : parts) {
        ram(p.start);
        xml += "<memory type=\"flash\" start=\"0x" + hexNumber(p.start) + "\" length=\"0x" + hexNumber(p.end - p.start) +
               "\"><property name=\"blocksize\">0x" + hexNumber(p.sector) + "</property></memory>";
        at = p.end;
    }
    ram(uint64_t(1) << 32);
    return xml + "</memory-map>";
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
    if (const State s = c.state(); s != State::Halted)
        throw std::runtime_error(s == State::Held ? "the core is held in reset" : "the core is running");
}

class Session {
public:
    Session(LiveSampler &sampler, TcpSocket &socket, std::shared_ptr<const GdbServer::Target> target, bool catchFaults)
        : m_sampler(sampler), m_socket(socket), m_catchFaults(catchFaults), m_target(std::move(target))
    {
        if (!m_target)
            return;
        m_flash = flashParts(m_target->flash);
        m_rtos = findRtos(m_target->program);
        if (m_rtos && !m_rtos->current()) // one that uses several cores
            m_rtos.reset();
    }

    void run(const std::atomic<bool> &stop, const std::atomic<bool> &leaveHalted);

private:
    void loop(const std::atomic<bool> &stop, const std::atomic<bool> &leaveHalted);
    enum class Input { Packet, Break, Nothing, Closed };
    Input receive(std::string &packet, int timeoutMs);
    void send(const std::string &payload);
    void sendRaw(std::string_view data) { m_socket.send(data, 30000); }
    void core(const std::function<void(Memory &, RunControl &)> &f) { m_sampler.call(f); }

    std::string handle(std::string_view packet); // may be kNoReply
    std::string stopReply();
    std::string readRegisters(size_t first, size_t count);
    void writeRegisters(size_t first, const std::vector<uint8_t> &data);
    std::string point(std::string_view packet);
    std::string monitor(const std::string &command);
    void go(bool step);

    // One source line, or part of it: GDB wants to hear when the core leaves it.
    struct Range {
        uint32_t start = 0, end = 0;
        uint32_t task = 0, exception = 0; // whoever is to leave it
        std::vector<uint32_t> exits; // breakpoints of ours, while it runs
        bool running = false;
        bool known = true; // as far as we know, its exits can be found
    };
    void goThrough(uint32_t start, uint32_t end);
    bool stepInRange(RunControl &c); // some; returns whether that was all
    void runInRange(Memory &m, RunControl &c); // if that is possible
    bool leftRange(Memory &m, RunControl &c);   // after a halt; lets it run on if not
    uint32_t taskNow(Memory &m);

    // Tasks. These are for within core().
    void findTasks(Memory &m);
    void findCurrent(Memory &m, RunControl &c);
    std::optional<std::map<uint8_t, uint32_t>> registersOf(Memory &m, uint32_t task);

    void writeFlash(uint32_t address, std::string_view data);
    std::string programFlash();
    std::string threadList();
    std::string part(const std::string &document, std::string_view request);

    LiveSampler &m_sampler;
    TcpSocket &m_socket;
    std::string m_buffer;
    bool m_ack = true, m_running = false, m_fresh = false, m_done = false;
    std::chrono::steady_clock::time_point m_interrupted; // when it was not running
    std::vector<Reg> m_regs;
    // Shown in place of the core's own, until it runs.
    std::optional<std::map<uint8_t, uint32_t>> m_saved;

    const bool m_catchFaults;
    const std::shared_ptr<const GdbServer::Target> m_target;
    std::unique_ptr<Rtos> m_rtos; // null without one
    std::optional<uint32_t> m_interruptedStack; // the stack pointer of the task under an interrupt
    bool m_idle = false;          // there are threads, but none has the core
    bool m_listed = false;        // m_rtos is as of this halt
    std::string m_threads;        // the document that GDB is reading
    uint32_t m_current = 1;       // the thread that has the core: a task's id, or 1 if there are none
    uint32_t m_selected = 0;      // whose registers GDB wants, 0 for the one that has the core

    std::optional<Range> m_range;
    std::set<uint32_t> m_points; // GDB's own breakpoints

    std::vector<FlashPart> m_flash;
    bool m_erased = false;
    std::map<uint32_t, Bytes> m_toFlash; // by address, until GDB says that this is all
};

void Session::send(const std::string &payload)
{
    sendRaw(rsp::frame(payload));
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
                sendRaw(result == rsp::Parse::Packet ? "+" : "-");
            if (result == rsp::Parse::Packet)
                return Input::Packet;
            continue;
        }
        if (m_buffer.size() > 1 << 20)
            return Input::Closed;
        char data[4096];
        std::optional<std::string_view> some;
        try {
            some = m_socket.receive(data, sizeof data, timeoutMs);
        } catch (const std::exception &) {
            return Input::Closed;
        }
        if (!some)
            return Input::Nothing;
        m_buffer.append(*some);
    }
}

void Session::findTasks(Memory &m)
{
    if (!m_rtos || std::exchange(m_listed, true))
        return;
    std::vector<uint32_t> before;
    for (const auto &t : m_rtos->tasks())
        before.push_back(t.id);
    m_rtos->clear();
    m_rtos->expect(before);
    Watcher reader;
    for (int i = 0; i < 40; i++) { // each round finds what the next one has to look at
        std::vector<uint32_t> words;
        m_rtos->addWords(words);
        reader.request(std::move(words));
        reader.finish(m);
        if (const auto s = reader.take())
            m_rtos->update(*s);
        if (!m_rtos->doubt().empty() || (i > 3 && (m_rtos->complete() || !m_rtos->started())))
            break;
    }
}

void Session::findCurrent(Memory &m, RunControl &c)
{
    // GDB takes the one it is told about for the selected one, too.
    m_selected = 0;
    m_listed = m_idle = false;
    const uint32_t before = std::exchange(m_current, 1);
    const auto stack = std::exchange(m_interruptedStack, {});
    if (!m_rtos || c.riscv()) // how kernels keep their tasks' registers there is not known here yet
        return;
    // Outside of interrupts, tasks have the process stack, and what runs before them the main one.
    // The kernel's variables can still be those from before a reset then.
    const auto state = c.readRegisters(std::array<uint8_t, 3>{16, 20, 18});
    if (!(state[0] & 0x1FF) && !(state[1] >> 24 & 2))
        return;
    // The kernel switches tasks in an interrupt, and names the next one some time before it leaves the
    // stack of the old one. Until then GDB has to see the old one, or its steps would never end.
    if (state[0] & 0x1FF) {
        m_interruptedStack = state[2];
        if (stack == state[2]) {
            m_current = before;
            return;
        }
    }
    // While GDB checks a breakpoint's condition this has to be quick, so the tasks are only looked
    // for if there were none before, and otherwise when GDB asks for them.
    if (!m_rtos->started() || !m_rtos->doubt().empty())
        findTasks(m);
    if (!m_rtos->started() || !m_rtos->doubt().empty())
        return;
    try {
        const uint32_t id = m.read32(m_rtos->current()->address);
        if (id > 1 && id < 0x80000000)
            m_current = id;
        m_idle = id == 0;
    } catch (const std::exception &) {
        m.clearErrors();
    }
}

std::optional<std::map<uint8_t, uint32_t>> Session::registersOf(Memory &m, uint32_t task)
{
    findTasks(m);
    for (const auto &t : m_rtos->tasks())
        if (t.id == task)
            try {
                return readSavedRegisters(m, t.saved);
            } catch (const std::exception &) {
                m.clearErrors();
            }
    return std::nullopt;
}

std::string Session::stopReply()
{
    std::string reply;
    core([&](Memory &m, RunControl &c) {
        findCurrent(m, c);
        const std::string thread = "thread:" + hexNumber(m_current) + ";";
        uint32_t address = 0;
        switch (c.reason(&address)) {
        case Reason::Request: reply = "T02" + thread; break; // SIGINT
        case Reason::Fault: reply = "T0b" + thread; break;   // SIGSEGV
        case Reason::Watchpoint: reply = "T05watch:" + hexNumber(address) + ";" + thread; break;
        default: reply = "T05" + thread; break;        // SIGTRAP
        }
    });
    return reply;
}

std::string Session::readRegisters(size_t first, size_t count)
{
    std::string out;
    core([&](Memory &m, RunControl &c) {
        needHalt(c);
        const bool other = m_selected && m_selected != m_current;
        const auto saved = other ? registersOf(m, m_selected) : m_saved;
        if (other && !saved) { // GDB shows them as unavailable
            for (size_t i = first; i < first + count; i++)
                out.append(m_regs.at(i).bits / 4, 'x');
            return;
        }
        std::vector<uint8_t> numbers;
        for (size_t i = first; i < first + count; i++) {
            const Reg &r = m_regs.at(i);
            numbers.push_back(r.number);
            if (r.bits == 64)
                numbers.push_back(uint8_t(r.number + 1));
        }
        std::vector<uint32_t> values;
        if (saved)
            for (const uint8_t n : numbers) // 0 for those that were not saved
                values.push_back(saved->contains(n) ? saved->at(n) : 0);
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
        if (m_saved || (m_selected && m_selected != m_current))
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
        if (type <= '1') {
            set ? c.setBreakpoint(address) : c.clearBreakpoint(address);
            set ? void(m_points.insert(address & ~1u)) : void(m_points.erase(address & ~1u));
            return;
        }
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
        const auto saved = savedContextFrom(command.substr(13));
        if (!saved)
            throw std::runtime_error("that is no address");
        core([&](Memory &m, RunControl &c) {
            needHalt(c);
            m_saved = readSavedRegisters(m, *saved);
            if (m_saved && c.riscv())
                for (const uint8_t n : {3, 4}) // GP never changes, and not every kernel saves TP
                    m_saved->try_emplace(n, c.readRegister(n));
        });
        if (!m_saved)
            throw std::runtime_error("no saved registers there");
    } else if (command == "halt") {
        core([](Memory &, RunControl &c) { c.halt(); });
    } else if (command == "reset" || command == "reset halt") {
        // GDB takes the target to be halted after any monitor command.
        m_saved.reset();
        core([&](Memory &m, RunControl &c) {
            c.reset(true);
            if (c.state() == State::Held)
                throw std::runtime_error("the chip was reset, and this core waits for another one to start it. Connect again then");
            if (m_rtos)
                m_rtos->clear();
            findCurrent(m, c);
        });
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
        send("T02thread:" + hexNumber(m_current) + ";");
        return;
    }
    m_saved.reset();
    core([&](Memory &, RunControl &c) { step ? c.step() : c.resume(); });
    m_running = m_fresh = true; // a step has already ended, and is reported like any other halt
}

void Session::writeFlash(uint32_t address, std::string_view data)
{
    if (data.empty())
        return;
    const uint64_t end = uint64_t(address) + data.size();
    if (std::none_of(m_flash.begin(), m_flash.end(), [&](const auto &p) { return address >= p.start && address < p.end; }) || end > uint64_t(1) << 32)
        throw std::runtime_error("no flash there");
    // It comes in pieces that follow on from each other.
    if (auto it = m_toFlash.upper_bound(address); it != m_toFlash.begin())
        if (auto &[start, bytes] = *std::prev(it); uint64_t(start) + bytes.size() == address) {
            bytes.insert(bytes.end(), data.begin(), data.end());
            return;
        }
    m_toFlash[address].assign(data.begin(), data.end());
}

std::string Session::programFlash()
{
    ProgramImage image;
    for (auto &[address, bytes] : std::exchange(m_toFlash, {}))
        image.segments.push_back({address, std::move(bytes)});
    const bool erased = std::exchange(m_erased, false);
    std::string text;
    try {
        if (image.segments.empty()) {
            if (erased)
                throw std::runtime_error("bmdebug does not erase flash without writing to it");
            return "OK";
        }
        ProgramResult result;
        ProgramProgress progress;
        log("GDB programs the flash");
        core([&](Memory &m, RunControl &c) {
            m_saved.reset();
            const auto &first = image.segments.front();
            if (first.data.size() >= 8) { // a vector table, if that is one
                uint32_t entry = 0;
                std::memcpy(&entry, &first.data[4], 4);
                if ((entry & 1) && entry - first.address < first.data.size())
                    image.entry = entry & ~1u;
            }
            result = programTarget(m, c, m_target->flash, image, AfterProgram::Halt, progress);
            m_sampler.compareProgram(m);
            if (m_rtos)
                m_rtos->clear();
            findCurrent(m, c);
        });
        text = result.byServer ? "Programmed and checked " + std::to_string(result.bytes) + " bytes. The GDB server writes only what differs"
             : result.written ? "Programmed and checked " + std::to_string(result.bytes) + " bytes. " + std::to_string(result.written) + " of " +
                                    std::to_string(result.sectors) + " sectors had changed"
                              : "The flash already holds this program, so nothing was written";
        log(text); // GDB has no place for it here
        return "OK";
    } catch (const std::exception &e) {
        text = std::string("Programming failed: ") + e.what();
    }
    logProblem(text);
    return "E." + text;
}

uint32_t Session::taskNow(Memory &m)
{
    const uint32_t at = m_rtos ? m_rtos->current()->address : m_target ? m_target->currentTask : 0;
    try {
        return at ? m.read32(at) : 0;
    } catch (const std::exception &) {
        m.clearErrors();
        return 0;
    }
}

void Session::goThrough(uint32_t start, uint32_t end)
{
    go(true);
    if (!m_running) // interrupted
        return;
    m_range.emplace();
    m_range->start = start;
    m_range->end = end;
}

bool Session::stepInRange(RunControl &c)
{
    for (int i = 0; i < 25; i++) {
        const uint32_t pc = c.pc();
        if (pc < m_range->start || pc >= m_range->end || m_points.contains(pc) || c.state() != State::Halted || c.reason() != Reason::Step)
            return true;
        c.step();
    }
    return false;
}

// A loop can take very long to step through. It can also wait for an interrupt, and none comes while
// stepping. So once it takes a while, run to wherever this code can go.
void Session::runInRange(Memory &m, RunControl &c)
{
    Range &r = *m_range;
    r.known = false; // unless it works out
    if (c.riscv() || r.end <= r.start || r.end - r.start > 4096)
        return;
    const auto exits = codeExits(r.start, m.readBytes(r.start, r.end - r.start));
    if (!exits)
        return;
    try {
        for (const uint32_t address : *exits)
            if (!m_points.contains(address)) {
                c.setBreakpoint(address);
                r.exits.push_back(address);
            }
    } catch (const std::exception &) { // there are not that many
        for (const uint32_t address : std::exchange(r.exits, {}))
            c.clearBreakpoint(address);
        return;
    }
    r.known = r.running = true;
    r.task = taskNow(m);
    r.exception = c.readRegister(16) & 0x1FF;
    c.resume();
}

bool Session::leftRange(Memory &m, RunControl &c)
{
    Range &r = *m_range;
    const uint32_t pc = c.pc();
    if (c.reason() == Reason::Breakpoint && std::find(r.exits.begin(), r.exits.end(), pc) != r.exits.end() &&
        ((c.readRegister(16) & 0x1FF) != r.exception || taskNow(m) != r.task)) { // another task got there, or an interrupt
        c.resume();
        return false;
    }
    for (const uint32_t address : std::exchange(r.exits, {}))
        c.clearBreakpoint(address);
    return true;
}

std::string Session::threadList()
{
    core([&](Memory &m, RunControl &) { findTasks(m); });
    std::string xml = "<?xml version=\"1.0\"?><threads>";
    bool current = false;
    if (m_current != 1 || m_idle) // or there are none now
        for (const auto &t : m_rtos->tasks()) {
            if (t.id <= 1 || t.id >= 0x80000000) // GDB on Windows has 32 bits, with a sign
                continue;
            current |= t.id == m_current;
            const char *state = "";
            switch (t.state) {
            case RtosTask::State::Running: state = "running"; break;
            case RtosTask::State::Ready: state = "ready"; break;
            case RtosTask::State::Blocked: state = "blocked"; break;
            case RtosTask::State::Suspended: state = "suspended"; break;
            case RtosTask::State::Deleted: state = "deleted"; break;
            }
            xml += "<thread id=\"" + hexNumber(t.id) + "\" name=\"" + escaped(t.name) + "\">" + state + ", priority " + std::to_string(t.priority) +
                   (t.waitingFor.empty() ? "" : ", waits for " + escaped(t.waitingFor)) + "</thread>";
        }
    if (!current) // GDB was told that it is there
        xml += "<thread id=\"" + hexNumber(m_current) + (m_idle ? "\" name=\"(idle)\">running</thread>" : "\"/>");
    return xml + "</threads>";
}

// The piece of a document that a request such as "...:0,ffb" is for.
std::string Session::part(const std::string &document, std::string_view request)
{
    request.remove_prefix(request.rfind(':') + 1);
    const uint32_t offset = number(request), length = number(request);
    if (offset >= document.size())
        return "l";
    return (document.size() - offset <= length ? "l" : "m") + document.substr(offset, length);
}

std::string Session::handle(std::string_view p)
{
    const auto is = [&](std::string_view prefix) { return p.starts_with(prefix); };
    if (p.empty())
        return "";
    if (is("qSupported"))
        return std::string("PacketSize=1000;qXfer:features:read+;QStartNoAckMode+;vContSupported+") + (m_rtos ? ";qXfer:threads:read+" : "") +
               (m_flash.empty() ? "" : ";qXfer:memory-map:read+");
    if (p == "QStartNoAckMode") {
        send("OK");
        m_ack = false;
        return kNoReply; // answered already
    }
    if (is("qXfer:features:read:target.xml:"))
        return part(targetXml(m_regs), p);
    if (is("qXfer:memory-map:read:") && !m_flash.empty())
        return part(memoryMap(m_flash), p);
    if (is("qXfer:threads:read:") && m_rtos) {
        if (is("qXfer:threads:read::0,") || m_threads.empty())
            m_threads = threadList();
        return part(m_threads, p);
    }
    if (is("vFlashErase:") && !m_flash.empty()) {
        m_erased = true; // along with what is written there
        return "OK";
    }
    if (is("vFlashWrite:") && !m_flash.empty()) {
        p.remove_prefix(12);
        const size_t colon = p.find(':');
        if (colon == std::string_view::npos)
            return "E01";
        std::string_view address = p.substr(0, colon);
        writeFlash(number(address), p.substr(colon + 1));
        return "OK";
    }
    if (p == "vFlashDone" && !m_flash.empty())
        return programFlash();
    if (is("qRcmd,")) {
        const auto text = unhex(p.substr(6));
        return monitor(std::string(text.begin(), text.end()));
    }
    if (p == "qAttached")
        return "1";
    if (p == "qC")
        return "QC" + hexNumber(m_current);
    if (p == "qfThreadInfo")
        return "m" + hexNumber(m_current);
    if (p == "qsThreadInfo")
        return "l";
    if (p == "vCont?")
        return "vCont;c;C;s;S;r";
    if (is("vCont;")) {
        // Only the thread that has the core can step. For another one, GDB gets to see where the core is.
        if (p.at(6) == 'r') {
            p.remove_prefix(7);
            const uint32_t start = number(p);
            goThrough(start, number(p));
            return kNoReply;
        }
        go(p.at(6) == 's' || p.at(6) == 'S');
        return kNoReply;
    }
    switch (p[0]) {
    case '?': return stopReply();
    case 'H':
        if (is("Hg")) {
            p.remove_prefix(2);
            m_selected = p.starts_with('-') ? 0 : number(p);
        }
        return "OK";
    case 'T': {
        p.remove_prefix(1);
        const uint32_t id = number(p);
        if (id == m_current)
            return "OK";
        core([&](Memory &m, RunControl &) { findTasks(m); });
        return m_rtos && std::any_of(m_rtos->tasks().begin(), m_rtos->tasks().end(), [id](const auto &t) { return t.id == id; }) ? "OK" : "E01";
    }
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
        core([&](Memory &m, RunControl &c) {
            try {
                data = m.readBytes(address, length);
            } catch (const std::runtime_error &) {
                // After a jump into nowhere, GDB wants to see code there, or in the first 100 bytes of all, before it goes on to the caller.
                m.clearErrors();
                if (!c.riscv() || length > 8 || c.state() != State::Halted || c.reason() != Reason::Fault)
                    throw;
                const uint32_t pc = c.pc();
                if (address - pc >= 8 && (address >= 0x100 || readable(m, pc)))
                    throw;
                data.assign(length, 0);
            }
        });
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

void Session::run(const std::atomic<bool> &stop, const std::atomic<bool> &leaveHalted)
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
        loop(stop, leaveHalted);
    } catch (const std::exception &) {
        goodbye();
        throw;
    }
    goodbye();
}

void Session::loop(const std::atomic<bool> &stop, const std::atomic<bool> &leaveHalted)
{
    // GDB expects a halted target from the start.
    core([&](Memory &, RunControl &c) {
        if (c.state() == State::Held)
            throw std::runtime_error("the core is held in reset, until another core starts it");
        c.halt();
        c.catchFaults(m_catchFaults);
        m_regs = c.riscv() ? riscvRegisters() : registers(c.hasFpu());
    });
    while (!stop && !m_done) {
        std::string packet;
        const bool stepping = m_running && m_range && !m_range->running;
        const Input input = receive(packet, stepping ? 0 : m_running ? 10 : 100);
        if (input == Input::Closed)
            break;
        if (m_sampler.status().state != LiveSampler::State::Running) {
            m_running |= input == Input::Packet; // it waits for an answer
            return; // the connection was stopped in the window
        }
        if (input == Input::Break) {
            if (m_running)
                core([&](Memory &, RunControl &c) {
                    c.halt();
                    if (m_range) {
                        for (const uint32_t address : m_range->exits)
                            c.clearBreakpoint(address);
                        m_range.reset();
                    }
                });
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
            if (m_range) {
                core([&](Memory &m, RunControl &c) {
                    halted = m_range->running ? c.state() == State::Halted && leftRange(m, c) : stepInRange(c);
                    if (!halted && !m_range->running && m_range->known)
                        runInRange(m, c);
                });
                if (halted)
                    m_range.reset();
            }
            if (halted) {
                m_running = false;
                send(stopReply());
            }
        }
    }
    if (stop && leaveHalted && !m_done && !m_running) { // GDB takes its breakpoints out whenever the core stops
        core([](Memory &, RunControl &c) { c.catchFaults(false); });
        return;
    }
    if (!m_done || m_running) // closed without detaching
        core([](Memory &, RunControl &c) { c.detach(); });
}

} // namespace

GdbServer::GdbServer(LiveSampler &sampler, uint16_t port) : m_sampler(sampler)
{
    try {
        m_listener = TcpSocket::listen(port);
    } catch (const std::exception &e) {
        throw std::runtime_error("cannot listen on port " + std::to_string(port) + ": " + e.what());
    }
    m_port = m_listener.port();
    m_thread = std::thread([this] { run(); });
}

void GdbServer::setTarget(std::shared_ptr<const Target> target)
{
    const std::lock_guard lock(m_mutex);
    m_target = std::move(target);
}

GdbServer::~GdbServer()
{
    m_stop = true;
    m_thread.join();
}

void GdbServer::run()
{
    while (!m_stop) {
        TcpSocket client = m_listener.accept(100);
        if (!client)
            continue;
        m_connected = true;
        try {
            std::shared_ptr<const Target> target;
            {
                const std::lock_guard lock(m_mutex);
                target = m_target;
            }
            Session(m_sampler, client, std::move(target), m_catchFaults).run(m_stop, m_leaveHalted);
        } catch (const std::exception &) { // no target, or GDB vanished
            try {
                m_sampler.call([](Memory &, RunControl &c) { c.detach(); });
            } catch (const std::exception &) {
            }
        }
        m_connected = false;
    }
}

} // namespace probe
