#include "app/script_host.h"
#include "app/packs.h"
#include "app/profile.h"
#include "app/task_load.h"
#include "probe/esp_image.h"
#include "probe/core_file.h"
#include "probe/elf_symbols.h"
#include "probe/faults.h"
#include "probe/flash.h"
#include "probe/watcher.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QSaveFile>
#include <QSettings>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <cxxabi.h>
#include <limits>
#include <stdexcept>
#include <thread>

using namespace probe;
using State = LiveSampler::State;

namespace {

constexpr size_t kMostSamples = 30'000'000; // numbers in a recording: 240 MB
constexpr size_t kMostText = 16 << 20;
constexpr uint32_t kMostBytes = 4 << 20;

// What a script can tell apart by its kind.
struct ScriptError : std::runtime_error {
    ScriptError(const char *k, const QString &text) : std::runtime_error(text.toStdString()), kind(k) { }
    const char *kind;
};

[[noreturn]] void fail(const QString &text) { throw ScriptError("error", text); }

// JSON has no NaN and no numbers above 2^63.
QJsonValue number(double v)
{
    if (std::isfinite(v))
        return v;
    return QJsonObject{{"$float", std::isnan(v) ? "nan" : v > 0 ? "inf" : "-inf"}};
}
QJsonValue number(uint64_t v)
{
    if (v <= uint64_t(std::numeric_limits<qint64>::max()))
        return qint64(v);
    return QJsonObject{{"$int", QString::number(v)}};
}

uint64_t littleEndian(const Bytes &bytes, uint32_t at, uint32_t size)
{
    uint64_t v = 0;
    if (size > 8 || size_t(at) + size > bytes.size())
        fail(QStringLiteral("the debug information does not fit the variable"));
    std::memcpy(&v, bytes.data() + at, size);
    return v;
}

QString text(const QJsonObject &r, const char *name)
{
    const QString s = r.value(QLatin1String(name)).toString();
    if (s.isEmpty())
        fail(QStringLiteral("\"%1\" is missing").arg(QLatin1String(name)));
    return s;
}

uint32_t address(const QJsonObject &r, const char *name)
{
    const qint64 v = r.value(QLatin1String(name)).toInteger(-1);
    if (v < 0 || v > UINT32_MAX)
        fail(QStringLiteral("\"%1\" has to be a number of 32 bits").arg(QLatin1String(name)));
    return uint32_t(v);
}

QByteArray contentOf(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        fail(QStringLiteral("cannot read %1: %2").arg(path, file.errorString()));
    return file.readAll();
}
QByteArray hashOf(const QByteArray &content) { return QCryptographicHash::hash(content, QCryptographicHash::Sha256).toHex(); }

std::optional<uint8_t> registerNumber(const QString &name, bool riscv)
{
    const QString n = name.toLower();
    if (riscv) {
        static const QStringList names = {"zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2", "s0", "s1", "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7", "s2", "s3", "s4",
                                          "s5", "s6", "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6", "pc", "mstatus", "mcause", "mepc", "mtval", "mtvec", "mie", "mip", "mscratch"};
        if (const auto i = names.indexOf(n == QLatin1String("fp") ? QStringLiteral("s0") : n); i >= 0)
            return uint8_t(i);
        bool numbered = false;
        const uint i = n.mid(1).toUInt(&numbered);
        return numbered && n[0] == QLatin1Char('x') && i < 32 ? std::optional(uint8_t(i)) : std::nullopt;
    }
    static const QStringList named = {"sp", "lr", "pc", "xpsr", "msp", "psp"};
    if (const auto i = named.indexOf(n); i >= 0)
        return uint8_t(13 + i);
    bool ok = false;
    const uint i = n.mid(1).toUInt(&ok);
    if (ok && n[0] == QLatin1Char('r') && i < 16)
        return uint8_t(i);
    if (ok && n[0] == QLatin1Char('s') && i < 32)
        return uint8_t(64 + i);
    return std::nullopt;
}

const char *stateName(RunControl::State s)
{
    switch (s) {
    case RunControl::State::Running: return "running";
    case RunControl::State::Sleeping: return "sleeping";
    case RunControl::State::Halted: return "halted";
    case RunControl::State::LockedUp: return "locked up";
    case RunControl::State::Held: return "held in reset";
    }
    return "";
}

const char *reasonName(RunControl::Reason r)
{
    switch (r) {
    case RunControl::Reason::None: return "";
    case RunControl::Reason::Request: return "request";
    case RunControl::Reason::Step: return "step";
    case RunControl::Reason::Breakpoint: return "breakpoint";
    case RunControl::Reason::Watchpoint: return "watchpoint";
    case RunControl::Reason::Fault: return "fault";
    case RunControl::Reason::Reset: return "reset";
    }
    return "";
}

std::optional<Endpoint::Kind> kindOf(const QString &name)
{
    if (name == QLatin1String("cmsis-dap"))
        return Endpoint::Kind::CmsisDap;
    if (name == QLatin1String("jlink"))
        return Endpoint::Kind::JLink;
    if (name == QLatin1String("esp-jtag"))
        return Endpoint::Kind::EspJtag;
    return std::nullopt;
}

// The name without what the compiler adds to it, such as "app::Motor::step".
std::string plainName(const std::string &symbol)
{
    int status = 0;
    const std::unique_ptr<char, void (*)(void *)> plain(abi::__cxa_demangle(symbol.c_str(), nullptr, nullptr, &status), std::free);
    if (status != 0 || !plain)
        return symbol;
    std::string s = plain.get();
    return s.substr(0, s.find('('));
}

Chip chipFor(const QString &name, const QString &pack)
{
    std::vector<Chip> found;
    for (const QString &p : findPacks(pack.isEmpty() ? QStringList() : QStringList{pack})) {
        try {
            for (const Chip &c : chipsIn(p)) {
                if (c.name.compare(name, Qt::CaseInsensitive) == 0)
                    return c;
                if (c.name.startsWith(name, Qt::CaseInsensitive))
                    found.push_back(c);
            }
        } catch (const std::exception &) { // another pack may have it
        }
    }
    if (found.empty())
        fail(QStringLiteral("no CMSIS pack here has a chip named %1. Install one with \"pyocd pack install\", or give pack=\"FILE.pack\"").arg(name));
    // Those that only differ in their housing have the same flash.
    return found.front();
}

} // namespace

QJsonObject ScriptHost::handle(const QJsonObject &request)
{
    QJsonObject answer;
    if (request.contains(QLatin1String("id")))
        answer["id"] = request["id"];
    const auto failed = [&](const char *kind, const char *what) {
        answer["error"] = QString::fromUtf8(what);
        answer["kind"] = QLatin1String(m_open && m_sampler.status().state != State::Running ? "connection" : kind);
        if (const auto s = m_sampler.status(); m_open && s.state == State::Failed && !s.error.empty())
            answer["error"] = QStringLiteral("the connection was lost: %1").arg(QString::fromStdString(s.error));
    };
    try {
        answer["result"] = carryOut(request["do"].toString(), request);
    } catch (const ScriptError &e) {
        failed(e.kind, e.what());
    } catch (const std::exception &e) {
        failed("error", e.what());
    }
    return answer;
}

void ScriptHost::close()
{
    m_recording.reset();
    if (!m_window) // which does it in release()
        endTrace(), endWrites();
    m_trace.reset();
    m_writes.reset();
    m_text = false;
    m_channels.reset();
    m_collected.clear();
    if (m_window) {
        // The window stays connected, and the core as it is, so that it shows how things ended.
        if (std::exchange(m_open, false)) {
            try {
                m_sampler.call([this](Memory &, RunControl &c) {
                    for (const uint32_t at : m_breakpoints)
                        c.clearBreakpoint(at);
                    for (const auto &[at, size, access] : m_watchpoints)
                        c.clearWatchpoint(at, size, access);
                    c.catchFaults(false);
                });
            } catch (const std::exception &) { // the connection is gone, and all that with it
            }
        }
        m_breakpoints.clear();
        m_watchpoints.clear();
        try {
            m_window->release();
        } catch (const std::exception &) { // so is the window
        }
        return;
    }
    if (std::exchange(m_open, false) && m_faults) {
        try {
            m_sampler.call([](Memory &, RunControl &c) { c.catchFaults(false); });
        } catch (const std::exception &) { // the connection is gone anyway
        }
    }
    m_sampler.stop(); // removes the breakpoints, and lets the core run
    m_sampler.setVariables({});
}

void ScriptHost::call(const std::function<void(Memory &, RunControl &)> &f)
{
    if (!m_open)
        throw ScriptError("connection", QStringLiteral("not connected"));
    m_sampler.call(f);
}

const Program &ScriptHost::elf() const
{
    if (!m_program)
        fail(QStringLiteral("this needs the ELF of the program"));
    return *m_program;
}

Node ScriptHost::node(const QString &name)
{
    auto n = elf().node(name.toStdString());
    if (!n)
        fail(QStringLiteral("there is no variable \"%1\" in %2").arg(name, QFileInfo(m_path).fileName()));
    if (n->via) {
        call([&](Memory &m, RunControl &) { probe::place(elf(), *n, m); });
        if (!n->placed())
            fail(QStringLiteral("the pointer to \"%1\" does not lead anywhere").arg(name));
    }
    return *n;
}

QJsonValue ScriptHost::carryOut(const QString &what, const QJsonObject &r)
{
    if (what == "probes") {
        QJsonArray all;
        const QString only = r["probe"].toString();
        for (const char *kind : {"cmsis-dap", "jlink"})
            if (only.isEmpty() || only == QLatin1String(kind))
                for (const auto &p : listProbes(*kindOf(QLatin1String(kind))))
                    all.append(QJsonObject{{"probe", kind}, {"serial", QString::fromStdString(p.id)}, {"name", QString::fromStdString(p.name)},
                                           {"problem", QString::fromStdString(p.problem)}});
        return all;
    }
    if (what == "connect")
        return connect(r);
    if (what == "close") {
        close();
        return {};
    }
    if (what == "program")
        return program(r);
    if (what == "state")
        return state();
    if (what == "reset") {
        const bool halt = r["halt"].toBool();
        call([&](Memory &, RunControl &c) {
            c.reset(halt);
            c.catchFaults(m_faults);
        });
        m_channels.reset();
        return {};
    }
    if (what == "halt" || what == "resume" || what == "step") {
        call([&](Memory &, RunControl &c) { what == "halt" ? c.halt() : what == "resume" ? c.resume() : c.step(); });
        return {};
    }
    if (what == "wait_halt")
        return waitHalted(r["timeout"].toDouble(5));
    if (what == "breakpoint") {
        const uint32_t at = place(text(r, "place"));
        const bool on = r["on"].toBool(true);
        call([&](Memory &, RunControl &c) { on ? c.setBreakpoint(at) : c.clearBreakpoint(at); });
        if (on)
            m_breakpoints.insert(at);
        else
            m_breakpoints.erase(at);
        return qint64(at);
    }
    if (what == "run_to") {
        const uint32_t at = place(text(r, "place"));
        call([&](Memory &, RunControl &c) {
            c.halt();
            c.setBreakpoint(at);
            c.resume();
        });
        QJsonObject s;
        const auto clear = [&] {
            if (!m_breakpoints.contains(at))
                call([&](Memory &, RunControl &c) { c.clearBreakpoint(at); });
        };
        try {
            s = waitHalted(r["timeout"].toDouble(5));
        } catch (const std::exception &) {
            clear();
            throw;
        }
        clear();
        if (uint32_t(s["pc"].toInteger()) != at)
            throw ScriptError("halted", QStringLiteral("it did not get to %1: %2").arg(text(r, "place"), s["text"].toString()));
        return s;
    }
    if (what == "watchpoint") {
        const auto v = elf().scalar(node(text(r, "name")));
        if (!v || typeSize(v->type) > 4)
            fail(QStringLiteral("this only works for a number of at most 32 bits"));
        const QString access = r["access"].toString("write");
        const auto a = access == "write" ? RunControl::Access::Write : access == "read" ? RunControl::Access::Read : RunControl::Access::Any;
        const uint32_t size = v->bitSize ? 4 : typeSize(v->type), at = v->bitSize ? v->address & ~3u : v->address;
        const bool on = r["on"].toBool(true);
        call([&](Memory &, RunControl &c) { on ? c.setWatchpoint(at, size, a) : c.clearWatchpoint(at, size, a); });
        if (on)
            m_watchpoints.insert({at, size, a});
        else
            m_watchpoints.erase({at, size, a});
        return {};
    }
    if (what == "get") {
        const Node n = node(text(r, "name"));
        const TypeInfo &t = elf().types[size_t(n.type)];
        const uint32_t size = n.bitSize ? uint32_t(n.bitOffset + n.bitSize + 7) / 8 : t.size;
        if (size == 0 || size > kMostBytes)
            fail(QStringLiteral("the type of \"%1\" is not supported").arg(text(r, "name")));
        // Whole words, and in one go where the connection can.
        const uint32_t start = n.address & ~3u, words = (n.address + size - start + 3) / 4;
        Bytes bytes;
        call([&](Memory &m, RunControl &) { bytes = m.readBytes(start, 4 * words); });
        return value(n, bytes, start);
    }
    if (what == "set") {
        std::vector<Edit> all; // checked before anything is written
        const Node n = node(text(r, "name"));
        edits(n, r["value"], all);
        call([&](Memory &m, RunControl &) {
            for (const Edit &e : all)
                write(m, e);
        });
        return {};
    }
    if (what == "read") {
        const uint32_t at = address(r, "address"), size = address(r, "size");
        if (size > kMostBytes)
            fail(QStringLiteral("at most 4 MB at a time"));
        Bytes bytes;
        call([&](Memory &m, RunControl &) {
            try {
                bytes = m.readBytes(at, size);
            } catch (const std::exception &) {
                m.clearErrors();
                throw;
            }
        });
        return QString::fromLatin1(QByteArray(reinterpret_cast<const char *>(bytes.data()), qsizetype(bytes.size())).toBase64());
    }
    if (what == "write") {
        const uint32_t at = address(r, "address");
        const QByteArray data = QByteArray::fromBase64(r["data"].toString().toLatin1());
        call([&](Memory &m, RunControl &) {
            try {
                m.writeBytes(at, {reinterpret_cast<const uint8_t *>(data.data()), size_t(data.size())});
            } catch (const std::exception &) {
                m.clearErrors();
                throw;
            }
        });
        return {};
    }
    if (what == "register") {
        const bool riscv = m_sampler.status().riscv;
        const auto n = registerNumber(text(r, "name"), riscv);
        if (!n)
            fail(QStringLiteral("there is no register \"%1\"").arg(text(r, "name")));
        const bool isFloat = !riscv && *n >= 64;
        uint32_t v = 0;
        const bool set = r.contains(QLatin1String("value"));
        if (set)
            v = isFloat ? std::bit_cast<uint32_t>(float(r["value"].toDouble())) : address(r, "value");
        call([&](Memory &, RunControl &c) {
            if (c.state() != RunControl::State::Halted)
                fail(QStringLiteral("halt the core first"));
            set ? c.writeRegister(*n, v) : void(v = c.readRegister(*n));
        });
        return isFloat ? number(double(std::bit_cast<float>(v))) : QJsonValue(qint64(v));
    }
    if (what == "plot") {
        if (!m_window)
            fail(QStringLiteral("there is no window to plot in"));
        for (const auto &name : r["names"].toArray())
            m_window->plot(name.toString(), r["on"].toBool(true));
        return {};
    }
    if (what == "wait_until")
        return waitUntil(r);
    if (what == "snapshot")
        return saveSnapshot(text(r, "path"));
    if (what == "tasks")
        return tasks();
    if (what == "record") {
        startRecording(r);
        return {};
    }
    if (what == "recorded")
        return stopRecording();
    if (what == "trace") {
        startTrace();
        return {};
    }
    if (what == "traced")
        return stopTrace();
    if (what == "writes") {
        startWrites(r);
        return {};
    }
    if (what == "written")
        return stopWrites();
    if (what == "text")
        return takeText(r);
    if (what == "send") {
        const QByteArray data = r["text"].toString().toUtf8();
        const uint32_t control = elf().rttAddress;
        const int channel = r["channel"].toInt();
        qsizetype sent = 0;
        const auto end = Clock::now() + std::chrono::duration<double>(r["timeout"].toDouble(2));
        while (sent < data.size()) {
            call([&](Memory &m, RunControl &) {
                const auto channels = control ? readRtt(m, control) : std::nullopt;
                if (!channels || channel < 0 || size_t(channel) >= channels->down.size() || !channels->down[size_t(channel)].size)
                    fail(QStringLiteral("the program has no RTT buffer for input"));
                sent += qsizetype(rttPut(m, channels->down[size_t(channel)], {reinterpret_cast<const uint8_t *>(data.data()) + sent, size_t(data.size() - sent)}));
            });
            if (sent < data.size() && Clock::now() > end)
                throw ScriptError("timeout", QStringLiteral("the program does not read its input"));
            if (sent < data.size())
                wait(5);
        }
        return {};
    }
    fail(QStringLiteral("unknown request \"%1\"").arg(what));
}

void ScriptHost::begun(const LiveSampler::Status &status)
{
    if (status.state != State::Running)
        throw ScriptError("connection", QString::fromStdString(status.error.empty() ? "the window is not connected to a target" : status.error));
    m_open = true;
    call([&](Memory &, RunControl &c) { c.catchFaults(m_faults); });
}

QJsonValue ScriptHost::connect(const QJsonObject &r)
{
    m_faults = r["catch_faults"].toBool(true);
    close();
    m_program.reset();
    m_lines.reset();
    m_path = r["elf"].toString();
    if (m_window) {
        if (!m_path.isEmpty())
            m_path = QFileInfo(m_path).absoluteFilePath();
        try {
            const auto opened = m_window->open(m_path);
            m_path = opened.elf;
            m_server = opened.server;
            loadElf();
            while (m_sampler.status().state == State::Connecting)
                wait(5);
            begun(m_sampler.status());
        } catch (...) {
            close();
            throw;
        }
        const auto status = m_sampler.status();
        return QJsonObject{{"name", QString::fromStdString(status.connection)}, {"live", status.liveReads}, {"matches", !status.programMismatch}, {"elf", m_path}};
    }
    LiveSampler::Config config;
    if (!m_path.isEmpty()) {
        m_path = QFileInfo(m_path).absoluteFilePath();
        loadElf();
        config.codeAddress = m_program->codeAddress;
        config.code = m_program->code;
        config.spots = m_program->spots;
        try {
            config.entry = readImage(m_path.toStdString()).entry;
        } catch (const std::exception &) { // nothing to load, but there are variables
        }
    }
    m_server = r.contains(QLatin1String("server"));
    if (m_server) {
        const QString server = text(r, "server");
        const auto colon = server.lastIndexOf(QLatin1Char(':'));
        bool ok = false;
        config.endpoint.kind = Endpoint::Kind::GdbServer;
        config.endpoint.port = server.mid(colon + 1).toUShort(&ok);
        if (colon > 0)
            config.endpoint.host = server.left(colon).toStdString();
        if (!ok)
            fail(QStringLiteral("give the server as \"HOST:PORT\", such as \"localhost:3333\""));
    } else {
        const auto kind = kindOf(r["probe"].toString("cmsis-dap"));
        if (!kind)
            fail(QStringLiteral("the probe has to be \"cmsis-dap\" or \"jlink\""));
        config.endpoint.kind = *kind;
        config.endpoint.serial = r["serial"].toString().toStdString();
        config.endpoint.swdHz = uint32_t(std::clamp(r["speed"].toDouble(8e6), 1e4, 1e8));
        config.endpoint.pinReset = r["pin_reset"].toBool();
        const int core = r["core"].toInt();
        if (core < 0 || core > 15)
            fail(QStringLiteral("core has to be 0 for the first one, 1 for the second, and so on"));
        config.endpoint.core = unsigned(core);
    }
    m_sampler.start(std::move(config));
    while (m_sampler.status().state == State::Connecting && !m_gone)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto status = m_sampler.status();
    if (status.state != State::Running) {
        m_sampler.stop();
        throw ScriptError("connection", QString::fromStdString(status.error));
    }
    begun(status);
    return QJsonObject{{"name", QString::fromStdString(status.connection)}, {"live", status.liveReads}, {"matches", !status.programMismatch}};
}

void ScriptHost::loadElf()
{
    m_hash = hashOf(contentOf(m_path));
    m_program = readProgram(m_path.toStdString());
    m_lines = std::make_unique<SourceLines>(m_path.toStdString());
}

QJsonValue ScriptHost::saveSnapshot(const QString &path)
{
    CoreFile core;
    CaptureProgress progress;
    call([&](Memory &m, RunControl &c) {
        const auto before = c.state();
        const bool running = before == RunControl::State::Running || before == RunControl::State::Sleeping;
        if (running)
            c.halt();
        try {
            core = capture(m, c, elf().segments, progress);
        } catch (const std::exception &) {
            if (running)
                c.resume();
            throw;
        }
        if (running)
            c.resume();
    });
    CoreFile::Elf program{m_path.toStdString(), m_hash.toStdString(), QFileInfo(m_path).lastModified().toSecsSinceEpoch()};
    if (const QByteArray content = contentOf(m_path); hashOf(content) == m_hash) { // not if it was built again
        const QByteArray packed = qCompress(content);
        program.copy.assign(packed.begin(), packed.end());
    }
    core.programs.push_back(std::move(program));
    core.connection = m_sampler.status().connection;
    core.taken = QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")).toStdString();
    const Bytes bytes = writeCoreFile(core);
    QSaveFile out(path);
    // RAM can hold secrets, so this is for the user alone.
    if (!out.open(QIODevice::WriteOnly) || !out.setPermissions(QFile::ReadOwner | QFile::WriteOwner) ||
        out.write(reinterpret_cast<const char *>(bytes.data()), qint64(bytes.size())) != qint64(bytes.size()) || !out.commit())
        fail(QStringLiteral("could not write %1: %2").arg(path, out.errorString()));
    return qint64(bytes.size());
}

static void gotToMain(const ProgramResult &result)
{
    if (result.mainAfter)
        throw std::runtime_error("the program is loaded and runs, but did not get to main within " + std::to_string(result.mainAfter) + " seconds");
}

QJsonValue ScriptHost::program(const QJsonObject &r)
{
    elf();
    if (m_recording)
        fail(QStringLiteral("not while something is being recorded"));
    if (hashOf(contentOf(m_path)) != m_hash) // it was built again
        loadElf();
    const ProgramImage image = imageToProgram(m_path.toStdString());
    const bool ram = std::all_of(image.segments.begin(), image.segments.end(), [](const Segment &s) { return usuallyRam(s.address); });
    std::vector<FlashAlgorithm> algorithms;
    std::optional<Chip> chosen;
    if (!ram) {
        if (const QString chip = r["chip"].toString(); !chip.isEmpty()) {
            chosen = chipFor(chip, r["pack"].toString());
            if (!m_window)
                algorithms = flashAlgorithms(*chosen);
        } else if (!image.chip.empty()) {
            algorithms = flashAlgorithms(ownChip(QString::fromStdString(image.chip)));
        } else {
            // What was chosen in the window for this program.
            const QStringList known = QSettings().value(QStringLiteral("chips")).toMap().value(m_path).toStringList();
            if (known.size() == 3 && QFileInfo::exists(known[2]))
                algorithms = flashAlgorithms({known[0], known[1], known[2]});
            else if (!m_server)
                fail(QStringLiteral("say which chip this is, such as chip=\"MCXN947\""));
        }
    }
    if (m_window) {
        m_window->program(chosen, r["stop_at_main"].toBool());
        std::optional<ProgramResult> result;
        while (!(result = m_window->programmed(m_gone)))
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        call([&](Memory &, RunControl &c) { c.catchFaults(m_faults); });
        m_channels.reset();
        m_filter.reset();
        m_collected.clear();
        gotToMain(*result);
        return QJsonObject{{"bytes", qint64(result->bytes)}, {"sectors", qint64(result->sectors)}, {"written", qint64(result->written)}};
    }
    ProgramProgress progress;
    ProgramResult result;
    const auto after = r["stop_at_main"].toBool() ? AfterProgram::StopAtMain : AfterProgram::Run;
    call([&](Memory &m, RunControl &c) {
        result = programTarget(m, c, algorithms, image, after, progress);
        c.catchFaults(m_faults);
    });
    m_sampler.programLoaded();
    m_channels.reset();
    m_filter.reset();
    m_collected.clear(); // that was the old program's
    gotToMain(result);
    return QJsonObject{{"bytes", qint64(result.bytes)}, {"sectors", qint64(result.sectors)}, {"written", qint64(result.written)}};
}

uint32_t ScriptHost::place(const QString &name)
{
    bool ok = false;
    if (const uint32_t at = name.toUInt(&ok, 0); ok)
        return at & ~1u;
    elf();
    if (const auto colon = name.lastIndexOf(QLatin1Char(':')); colon > 0 && name[colon - 1] != QLatin1Char(':')) {
        const int line = name.mid(colon + 1).toInt(&ok);
        if (ok) {
            if (const auto at = m_lines->address(name.left(colon).toStdString(), line))
                return *at;
            fail(QStringLiteral("there is no code at %1").arg(name));
        }
    }
    const std::string wanted = name.toStdString();
    std::optional<uint32_t> found;
    for (const auto &f : readFunctions(m_path.toStdString()))
        if (f.name == wanted || plainName(f.name) == wanted) {
            if (found && *found != (f.address & ~1u))
                fail(QStringLiteral("there are several functions named %1. Give a line, such as \"main.c:42\"").arg(name));
            found = f.address & ~1u;
        }
    if (!found)
        fail(QStringLiteral("there is no function \"%1\" in %2").arg(name, QFileInfo(m_path).fileName()));
    return *found;
}

QJsonObject ScriptHost::state()
{
    RunControl::State core{};
    RunControl::Reason reason{};
    uint32_t pc = 0;
    std::vector<uint32_t> words, values;
    addFaultWords(words);
    std::sort(words.begin(), words.end());
    words.erase(std::unique(words.begin(), words.end()), words.end());
    std::string fault;
    call([&](Memory &m, RunControl &c) {
        core = c.state();
        if (core == RunControl::State::Halted) {
            reason = c.reason();
            pc = c.pc();
        }
        if (c.riscv()) {
            if (reason == RunControl::Reason::Fault)
                if (const auto report = readFaultReport(m, c); report.riscvFault)
                    fault = describeFault(*report.riscvFault);
            return;
        }
        try {
            for (const uint32_t w : words)
                values.push_back(m.read32(w));
        } catch (const std::exception &) { // a GDB server may not read these
            m.clearErrors();
            return;
        }
        const auto faults = readFaults(Snapshot(words, values, std::vector<bool>(words.size(), true)));
        if (faults && (inFaultHandler(*faults) || reason == RunControl::Reason::Fault || core == RunControl::State::LockedUp))
            fault = describeFault(*faults);
    });
    QJsonObject s{{"state", stateName(core)}, {"reason", reasonName(reason)}, {"fault", QString::fromStdString(fault)},
                  {"restarts", qint64(m_sampler.status().restarts)}, {"matches", !m_sampler.status().programMismatch}};
    QString text = QLatin1String(stateName(core));
    if (core == RunControl::State::Halted) {
        QString where = QStringLiteral("0x%1").arg(pc, 8, 16, QLatin1Char('0'));
        if (m_lines) {
            const auto p = m_lines->find(pc);
            const std::string function = p.function.empty() ? m_lines->symbol(pc) : p.function;
            s["function"] = QString::fromStdString(function);
            s["file"] = QString::fromStdString(p.file);
            s["line"] = p.line;
            if (!function.empty())
                where = QString::fromStdString(plainName(function));
            if (p.line)
                where += QStringLiteral(" (%1:%2)").arg(QString::fromStdString(p.file).section(QLatin1Char('/'), -1).section(QLatin1Char('\\'), -1)).arg(p.line);
        }
        s["pc"] = qint64(pc);
        text = QStringLiteral("halted in %1").arg(where);
        if (fault.empty() && reason != RunControl::Reason::None)
            text += QStringLiteral(", by a %1").arg(QLatin1String(reasonName(reason)));
    }
    if (!fault.empty())
        text += QStringLiteral(", fault: %1").arg(QString::fromStdString(fault));
    s["text"] = text;
    return s;
}

QJsonObject ScriptHost::waitHalted(double seconds)
{
    const auto end = Clock::now() + std::chrono::duration<double>(seconds);
    for (;;) {
        RunControl::State core{};
        call([&](Memory &, RunControl &c) { core = c.state(); });
        if (core == RunControl::State::Halted || core == RunControl::State::LockedUp)
            return state();
        if (Clock::now() > end)
            throw ScriptError("timeout", QStringLiteral("the core did not halt within %1 s").arg(seconds));
        wait(3);
    }
}

void ScriptHost::complainHalted(const QString &meanwhile)
{
    throw ScriptError("halted", QStringLiteral("%1 while waiting for %2").arg(state()["text"].toString(), meanwhile));
}

QJsonValue ScriptHost::waitUntil(const QJsonObject &r)
{
    const QString condition = text(r, "condition");
    const double seconds = r["timeout"].toDouble(5);
    const Expression e(condition.toStdString(), [&](const std::string &name) { return elf().find(name); });
    std::vector<Memory::Op> ops;
    const WordPlan plan(e.inputs());
    for (const uint32_t a : plan.addresses())
        ops.push_back({a});
    const auto end = Clock::now() + std::chrono::duration<double>(seconds);
    for (;;) {
        std::vector<double> values;
        RunControl::State core{};
        call([&](Memory &m, RunControl &c) {
            core = c.state(); // first, as it may halt in between
            const auto words = m.batch(ops);
            for (size_t i = 0; i < e.inputs().size(); i++)
                values.push_back(plan.value(i, words.data()));
        });
        const double v = e.evaluate(values);
        if (v != 0 && !std::isnan(v))
            return number(v);
        if (core == RunControl::State::Halted || core == RunControl::State::LockedUp)
            complainHalted(condition);
        if (Clock::now() > end) {
            QStringList now;
            for (size_t i = 0; i < values.size(); i++)
                now << QStringLiteral("%1 is %2").arg(QString::fromStdString(e.inputs()[i].name)).arg(values[i]);
            // Not every connection halts at a fault.
            const QString fault = state()["fault"].toString();
            throw ScriptError("timeout", QStringLiteral("waited %1 s for %2, but %3").arg(seconds).arg(condition, now.join(QStringLiteral(", "))) +
                                             (fault.isEmpty() ? QString() : QStringLiteral(". The program is in a fault handler: %1").arg(fault)));
        }
        wait(1);
    }
}

QJsonValue ScriptHost::takeText(const QJsonObject &r)
{
    if (!elf().rttAddress)
        fail(QStringLiteral("the program has no SEGGER RTT"));
    if (const int channel = r["channel"].toInt(); !m_text || channel != m_channel) {
        m_channel = channel;
        m_channels.reset();
        m_filter.reset();
        m_collected.clear();
        m_text = true;
        if (m_window)
            m_window->takeText(true);
    }
    const auto end = Clock::now() + std::chrono::duration<double>(r["timeout"].toDouble());
    for (;;) {
        RunControl::State core{};
        call([&](Memory &, RunControl &c) { core = c.state(); });
        takeRtt();
        if (!m_collected.empty() || Clock::now() >= end)
            break;
        if (core == RunControl::State::Halted || core == RunControl::State::LockedUp)
            complainHalted(QStringLiteral("text"));
        wait(5);
    }
    const auto s = QString::fromUtf8(m_collected.data(), qsizetype(m_collected.size()));
    m_collected.clear();
    return s;
}

void ScriptHost::takeRtt()
{
    m_lastText = Clock::now();
    if (!m_text || !m_open)
        return;
    const uint32_t control = elf().rttAddress;
    Bytes taken;
    call([&](Memory &m, RunControl &) {
        try {
            if (!m_channels)
                m_channels = readRtt(m, control);
            if (!m_channels || m_channel < 0 || size_t(m_channel) >= m_channels->up.size() || !m_channels->up[size_t(m_channel)].size) {
                m_channels.reset(); // the firmware may not be that far yet
                return;
            }
            taken = rttTake(m, m_channels->up[size_t(m_channel)]);
            const auto part = m_filter.feed(taken);
            m_collected.append(part.text.begin(), part.text.end());
            if (m_collected.size() > kMostText)
                m_collected.erase(0, m_collected.size() - kMostText);
        } catch (const RttChanged &) {
            m_channels.reset();
            m_filter.reset();
        }
    });
    if (m_window && !taken.empty())
        m_window->showText(m_channel, taken);
}

void ScriptHost::sample(const std::vector<Variable> &variables) { m_window ? m_window->sample(variables) : m_sampler.setVariables(variables); }

void ScriptHost::startRecording(const QJsonObject &r)
{
    if (m_recording)
        fail(QStringLiteral("something is being recorded already"));
    if (!m_sampler.status().liveReads)
        fail(QStringLiteral("this GDB server cannot read memory while the core runs"));
    Recording rec;
    const auto input = [&](const Variable &v) {
        const auto it = std::find(rec.inputs.begin(), rec.inputs.end(), v);
        if (it != rec.inputs.end())
            return size_t(it - rec.inputs.begin());
        rec.inputs.push_back(v);
        return rec.inputs.size() - 1;
    };
    std::vector<std::optional<size_t>> plain;
    if (r["kind"] == "profile") {
        if (m_sampler.status().riscv)
            fail(QStringLiteral("a RISC-V core does not tell where its program is while it runs, so there is no profile"));
        rec.kind = Recording::Kind::Profile;
        plain.push_back(input(Profile::counter()));
    } else if (r["kind"] == "load") {
        rec.kind = Recording::Kind::Load;
        const auto rtos = readTasks(false);
        const auto cores = rtos->currents();
        if (cores.empty())
            fail(QStringLiteral("this does not work with this kernel if it runs on several cores"));
        for (const auto &current : cores)
            plain.push_back(input(current));
        if (!m_sampler.status().riscv)
            plain.push_back(input({"interrupt", 0xE000ED04, Type::U32})); // ICSR
    }
    for (const auto &n : r["names"].toArray()) {
        const std::string name = n.toString().toStdString();
        if (const auto v = elf().find(name)) {
            plain.push_back(input(*v));
            continue;
        }
        if (elf().node(name))
            fail(QStringLiteral("\"%1\" cannot be recorded, only numbers of at most 32 bits").arg(n.toString()));
        rec.expressions.emplace_back(name, [&](const std::string &path) { return elf().find(path); });
        for (const auto &v : rec.expressions.back().inputs())
            input(v);
        plain.push_back(std::nullopt);
    }
    if (plain.empty())
        fail(QStringLiteral("say what to record"));
    size_t expression = rec.inputs.size();
    for (const auto &p : plain)
        rec.columns.push_back(p ? *p : expression++);
    rec.data.resize(plain.size() + 1);
    const auto status = m_sampler.status();
    rec.dropped = status.dropped;
    rec.restarts = status.restarts;
    if (!m_window)
        (void)m_sampler.poll(); // what is left of the last one
    sample(rec.inputs);
    m_recording = std::move(rec);
    // Only then does the script start to count the seconds: right after connecting, the sampler
    // first measures the core's clock.
    const auto end = Clock::now() + std::chrono::seconds(3);
    while (m_recording->data[0].empty()) {
        const auto s = m_sampler.status();
        if (s.state != State::Running || Clock::now() > end) {
            m_recording.reset();
            sample({});
            fail(QStringLiteral("no samples are coming"));
        }
        wait(2);
    }
}

void ScriptHost::takeSamples()
{
    for (auto &b : m_window ? m_window->samples() : m_sampler.poll()) {
        if (!m_recording)
            continue;
        Recording &rec = *m_recording;
        if (*b.variables != rec.inputs) { // the window samples what it plots as well
            std::vector<size_t> from{0};
            for (const auto &v : rec.inputs)
                if (const auto it = std::find(b.variables->begin(), b.variables->end(), v); it != b.variables->end())
                    from.push_back(1 + size_t(it - b.variables->begin()));
            if (from.size() != rec.inputs.size() + 1)
                continue;
            std::vector<double> rows;
            const size_t all = b.variables->size() + 1;
            rows.reserve(b.rows.size() / all * from.size());
            for (size_t i = 0; i + all <= b.rows.size(); i += all)
                for (const size_t c : from)
                    rows.push_back(b.rows[i + c]);
            b.rows = std::move(rows);
        }
        auto variables = rec.inputs;
        addResults(rec.expressions, variables, b.rows);
        const size_t width = variables.size() + 1, rows = b.rows.size() / width;
        for (size_t i = 0; i < rows; i++) {
            const double *row = &b.rows[i * width];
            // The sampler marks where it was interrupted with a row of NaN, 1 ns after the last one.
            // It is for drawing, and would only make a script's sums NaN.
            const bool mark = row[0] - std::exchange(rec.last, row[0]) < 2e-9 &&
                              std::all_of(row + 1, row + 1 + rec.inputs.size(), [](double v) { return std::isnan(v); });
            if (mark)
                continue;
            if (rec.data[0].size() * rec.data.size() >= kMostSamples) {
                rec.lost++;
                continue;
            }
            rec.data[0].push_back(row[0]);
            for (size_t c = 0; c < rec.columns.size(); c++)
                rec.data[c + 1].push_back(row[1 + rec.columns[c]]);
        }
    }
}

static QString packed(const std::vector<double> &all)
{
    return QString::fromLatin1(QByteArray(reinterpret_cast<const char *>(all.data()), qsizetype(all.size() * sizeof(double))).toBase64());
}

QJsonValue ScriptHost::stopRecording()
{
    if (!m_recording)
        fail(QStringLiteral("nothing is being recorded"));
    sample({});
    takeSamples();
    const Recording rec = std::move(*m_recording);
    m_recording.reset();
    const auto status = m_sampler.status();
    if (status.state != State::Running)
        throw ScriptError("connection", QString::fromStdString(status.error));
    if (rec.kind != Recording::Kind::Values) {
        QJsonObject result = rec.kind == Recording::Kind::Profile ? profileOf(rec) : loadOf(rec);
        result["seconds"] = rec.data[0].size() > 1 ? rec.data[0].back() - rec.data[0].front() : 0;
        return result;
    }
    QJsonArray columns;
    for (const auto &c : rec.data)
        columns.append(packed(c));
    return QJsonObject{{"start", rec.data[0].empty() ? 0 : rec.data[0].front()}, {"columns", columns}, {"lost", qint64(rec.lost + status.dropped - rec.dropped)}, {"restarts", qint64(status.restarts - rec.restarts)}};
}

void ScriptHost::startTrace()
{
    using S = LiveSampler::Status::Events;
    if (m_trace)
        fail(QStringLiteral("events are being recorded already"));
    if (!m_sampler.status().liveReads)
        fail(QStringLiteral("this GDB server cannot read memory while the core runs"));
    const auto last = elf().find("_SYSVIEW_Globals.LastTxTimeStamp"), dropped = elf().find("_SYSVIEW_Globals.DropCount");
    if (!last || !elf().rttAddress)
        fail(QStringLiteral("the program does not use SEGGER SystemView, or its SEGGER_SYSVIEW.c was compiled without -g"));
    Trace trace;
    trace.restarts = m_sampler.status().restarts;
    if (m_window) {
        trace.log = m_window->takeEvents(true); // with the names, if it was following them already
        trace.log.startOver();
    } else {
        (void)m_sampler.pollEvents();
        m_sampler.setEvents(EventSource{elf().rttAddress, last->address, dropped ? dropped->address : 0});
    }
    m_trace = std::move(trace);
    // As above, not before something comes.
    const auto end = Clock::now() + std::chrono::seconds(3);
    while (!m_trace->log.events()) {
        const auto s = m_sampler.status();
        if (s.state != State::Running || s.events == S::Failed || Clock::now() > end) {
            endTrace();
            m_trace.reset();
            if (s.state != State::Running)
                throw ScriptError("connection", QString::fromStdString(s.error));
            fail(s.events == S::Failed    ? QStringLiteral("no events: %1").arg(QString::fromStdString(s.eventsError))
                 : s.events == S::Waiting ? QStringLiteral("the program has not set up SystemView so far")
                                          : QStringLiteral("no events are coming"));
        }
        wait(2);
    }
    m_trace->from = m_trace->log.end();
    m_trace->log.startOver();
}

void ScriptHost::startWrites(const QJsonObject &r)
{
    using S = LiveSampler::Status::Swo;
    if (m_writes)
        fail(QStringLiteral("writes are being recorded already"));
    Writes writes;
    SwoConfig config;
    for (const auto &n : r["names"].toArray()) {
        const QString name = n.toString();
        const auto v = elf().find(name.toStdString());
        const size_t size = v ? typeSize(v->type) : 0;
        if (!v)
            fail(elf().node(name.toStdString()) ? QStringLiteral("writes to \"%1\" cannot be recorded, only to a number of 1, 2 or 4 bytes").arg(name)
                                                : QStringLiteral("there is no variable \"%1\". Expressions do not work here").arg(name));
        if (size > 4 || v->bitSize || v->address % size)
            fail(QStringLiteral("writes to \"%1\" cannot be recorded, only to an aligned variable of 1, 2 or 4 bytes that is not a bit-field").arg(name));
        if (std::any_of(writes.variables.begin(), writes.variables.end(), [&](const Variable &o) { return o.address == v->address; }))
            fail(QStringLiteral("\"%1\" is there twice").arg(name));
        writes.variables.push_back(*v);
        config.traced.push_back({v->address, uint32_t(size)});
    }
    if (writes.variables.empty())
        fail(QStringLiteral("say which variables"));
    if (writes.variables.size() > SwoConfig::kMostTraced)
        fail(QStringLiteral("the chip can only do that for %1 variables at once").arg(SwoConfig::kMostTraced));
    writes.times.resize(writes.variables.size());
    writes.values = writes.times;
    if (m_window) {
        if (r.contains(QLatin1String("baud")) || r.contains(QLatin1String("registers")) || r.contains(QLatin1String("trace_mhz")))
            fail(QStringLiteral("the window has its own settings for SWO, in its Target menu"));
        (void)m_window->written();
        m_window->traceWrites(writes.variables);
    } else {
        config.text = false;
        config.baud = uint32_t(r["baud"].toDouble(config.baud));
        config.writes = parseWrites(r["registers"].toString().toStdString());
        config.traceHz = uint32_t(r["trace_mhz"].toDouble() * 1e6 + 0.5);
        (void)m_sampler.pollSwo();
        m_sampler.setSwo(config);
    }
    m_writes = std::move(writes);
    // The block only begins once nothing can be missed any more. The chip says something now and then even if nothing is written,
    // unless it is halted, or its clock stands still while it sleeps.
    const auto end = Clock::now() + std::chrono::seconds(5);
    std::optional<uint64_t> bytes;
    std::optional<Clock::time_point> came;
    for (;;) {
        const auto s = m_sampler.status();
        QString problem;
        if (s.state != State::Running) {
            m_writes.reset();
            throw ScriptError("connection", QString::fromStdString(s.error));
        }
        if (s.swoSettled && s.swo == S::Failed)
            problem = QStringLiteral("no SWO: %1").arg(QString::fromStdString(s.swoError));
        else if (s.swoSettled && !s.swoWritesError.empty())
            problem = QStringLiteral("writes cannot be recorded: %1").arg(QString::fromStdString(s.swoWritesError));
        else if (s.swoSettled && s.swo == S::Running) {
            if (!bytes)
                bytes = s.swoBytes;
            if (s.core == RunControl::State::Halted)
                break;
            if (!came && s.swoBytes > *bytes)
                came = Clock::now();
            // With next to nothing to send, it can't get steady.
            if (came && (s.swoSteady || Clock::now() - *came > std::chrono::milliseconds(300)))
                break;
        }
        if (problem.isEmpty() && Clock::now() > end) {
            if (bytes && s.core == RunControl::State::Sleeping)
                break;
            problem = QStringLiteral("nothing comes through SWO. Is the pin connected to the probe?");
        }
        if (!problem.isEmpty()) {
            endWrites();
            m_writes.reset();
            fail(problem);
        }
        wait(2);
    }
    const auto s = m_sampler.status();
    if (s.core != RunControl::State::Halted) { // the chip began with one variable after the other
        if (m_window)
            m_window->traceWrites(m_writes->variables); // it passes on what has come
        takeWrites();
        for (auto *all : {&m_writes->times, &m_writes->values})
            for (auto &v : *all)
                v.clear();
        m_writes->partial = 0;
    }
    m_writes->missing = s.swoOverflows + s.swoLost;
    m_writes->restarts = s.restarts;
}

void ScriptHost::takeWrites()
{
    if (!m_writes)
        return;
    Writes &all = *m_writes;
    for (const auto &w : m_window ? m_window->written() : m_sampler.pollSwo().writes)
        for (size_t i = 0; i < all.variables.size(); i++) {
            Variable v = all.variables[i];
            if (v.address != w.address)
                continue;
            if (w.size < typeSize(v.type)) { // which part is not told
                all.partial++;
                continue;
            }
            if (all.times[i].size() * 2 * all.times.size() >= kMostSamples) {
                all.left++;
                continue;
            }
            v.address &= w.size - 1; // in what was written, which can be more
            all.times[i].push_back(w.time);
            all.values[i].push_back(decodeWord(v, w.value));
        }
}

void ScriptHost::endWrites()
{
    if (!m_writes)
        return;
    if (m_window)
        m_window->traceWrites({});
    else
        m_sampler.setSwo(std::nullopt);
}

QJsonValue ScriptHost::stopWrites()
{
    if (!m_writes)
        fail(QStringLiteral("no writes are being recorded"));
    wait(50); // what was written until now is on its way
    const auto status = m_sampler.status();
    endWrites();
    takeWrites();
    const Writes all = std::move(*m_writes);
    m_writes.reset();
    if (status.state != State::Running)
        throw ScriptError("connection", QString::fromStdString(status.error));
    double start = std::numeric_limits<double>::infinity();
    for (const auto &t : all.times)
        if (!t.empty())
            start = std::min(start, t.front());
    QJsonArray columns;
    for (size_t i = 0; i < all.times.size(); i++)
        columns.append(QJsonArray{packed(all.times[i]), packed(all.values[i])});
    const uint64_t missing = status.swoOverflows + status.swoLost;
    return QJsonObject{{"start", std::isfinite(start) ? start : 0}, {"columns", columns}, {"lost", qint64(all.left + (missing > all.missing ? missing - all.missing : 0))},
                       {"partial", qint64(all.partial)}, {"restarts", qint64(status.restarts - all.restarts)}};
}

void ScriptHost::takeEvents()
{
    if (m_trace)
        m_trace->log.add(m_window ? m_window->events() : m_sampler.pollEvents());
}

void ScriptHost::endTrace()
{
    if (!m_trace)
        return;
    if (m_window)
        m_window->takeEvents(false);
    else
        m_sampler.setEvents(std::nullopt);
}

QJsonValue ScriptHost::stopTrace()
{
    if (!m_trace)
        fail(QStringLiteral("no events are being recorded"));
    wait(20); // what the program recorded until now is on its way
    endTrace();
    takeEvents();
    Trace trace = std::move(*m_trace);
    m_trace.reset();
    EventLog &log = trace.log;
    const auto status = m_sampler.status();
    if (status.state != State::Running)
        throw ScriptError("connection", QString::fromStdString(status.error));
    log.forgetBefore(trace.from);
    if (const auto numbers = log.unnamedInterrupts(); !numbers.empty())
        call([&](Memory &m, RunControl &) {
            const uint32_t vectors = m.read32(0xE000ED08);
            for (const uint32_t n : numbers) {
                const uint32_t handler = m.read32(vectors + 4 * n) & ~1u;
                const auto p = m_lines->find(handler);
                const QString name = EventLog::handledBy(QString::fromStdString(plainName(p.function.empty() ? m_lines->symbol(handler) : p.function)));
                const auto key = EventLog::key(EventLog::What::Interrupt, n);
                log.setName(key, name.isEmpty() ? log.name(key) : name);
            }
        });

    using What = EventLog::What;
    std::map<EventLog::Key, int> numbers;
    QJsonArray who;
    const auto number = [&](EventLog::Key k) {
        const auto [it, added] = numbers.try_emplace(k, int(numbers.size()));
        if (added) {
            const char *kind = "";
            switch (EventLog::what(k)) {
            case What::Unknown: kind = "unknown"; break;
            case What::Paused: kind = "halted"; break;
            case What::Interrupt: kind = "interrupt"; break;
            case What::Task: kind = "task"; break;
            case What::Timer: kind = "timer"; break;
            case What::Idle: kind = "idle"; break;
            case What::Scheduler: kind = "scheduler"; break;
            case What::Mark: kind = "mark"; break;
            case What::Threads: kind = "threads"; break;
            }
            QJsonObject o{{"kind", kind}, {"name", log.name(k)}};
            if (const auto s = log.stats().find(k); s != log.stats().end()) {
                const auto &x = s->second;
                o["count"] = qint64(x.count);
                o["total"] = x.total;
                o["longest"] = x.longest;
                o["longest_at"] = x.longest > 0 ? QJsonValue(x.longestAt - trace.from) : QJsonValue();
                o["longest_wait"] = x.longestWait;
                o["longest_wait_at"] = x.longestWait > 0 ? QJsonValue(x.longestWaitAt - trace.from) : QJsonValue();
            }
            who.append(o);
        }
        return it->second;
    };
    for (const auto &[k, x] : log.stats())
        number(k);
    std::vector<double> runs, marked;
    for (size_t i = 0; i < log.runs().size(); i++) {
        const auto &r = log.runs()[i];
        const double end = i + 1 < log.runs().size() ? log.runs()[i + 1].begin : log.end();
        if (end > r.begin)
            runs.insert(runs.end(), {r.begin - trace.from, end - trace.from, double(number(r.key))});
    }
    for (const auto &m : log.marked())
        if (m.begin >= trace.from)
            marked.insert(marked.end(), {m.begin - trace.from, m.end - trace.from, double(number(m.key))});
    QJsonArray notes;
    for (const auto &n : log.notes()) {
        if (n.time < trace.from)
            continue;
        const char *level = "";
        switch (n.level) {
        case EventLog::Note::Level::Mark: level = "mark"; break;
        case EventLog::Note::Level::Message: level = "message"; break;
        case EventLog::Note::Level::Warning: level = "warning"; break;
        case EventLog::Note::Level::Error: level = "error"; break;
        case EventLog::Note::Level::Lost: level = "lost"; break;
        }
        notes.append(QJsonArray{n.time - trace.from, level, n.text});
    }
    return QJsonObject{{"start", trace.from}, {"seconds", log.end() - trace.from}, {"known", log.known()}, {"events", qint64(log.events())}, {"own_clock", status.eventsOtherClock}, {"lost", qint64(log.lost())},
                       {"restarts", qint64(status.restarts - trace.restarts)}, {"who", who}, {"runs", packed(runs)}, {"marked", packed(marked)}, {"notes", notes}};
}

QJsonObject ScriptHost::profileOf(const Recording &rec) const
{
    elf();
    Profile profile([this](uint32_t pc) {
        const auto p = m_lines->find(pc);
        return CodePlace{QString::fromStdString(plainName(p.function.empty() ? m_lines->symbol(pc) : p.function)), QString::fromStdString(p.file), p.line};
    });
    Profile::Counts counts;
    for (const double pc : rec.data[1])
        if (std::isfinite(pc) && pc != double(0xFFFFFFFF)) // halted
            counts[uint32_t(pc)]++;
    profile.restore(std::move(counts), 0);
    auto all = profile.all();
    while (!all.complete) // it stops now and then, for the sake of the window
        all = profile.all();
    if (all.unsupported)
        fail(QStringLiteral("this core does not tell where it is while it runs, so there is no profile"));
    if (!all.samples)
        fail(QStringLiteral("the core did not run, so there is no profile"));
    QJsonArray functions;
    for (const auto &f : all.functions) {
        QJsonArray lines;
        for (const auto &l : f.lines)
            lines.append(QJsonObject{{"file", l.file}, {"line", l.line}, {"address", qint64(l.address)}, {"samples", qint64(l.samples)}});
        functions.append(QJsonObject{{"name", f.name}, {"samples", qint64(f.samples)}, {"lines", lines}});
    }
    return {{"samples", qint64(all.samples)}, {"functions", functions}};
}

std::unique_ptr<Rtos> ScriptHost::readTasks(bool stacks)
{
    auto rtos = findRtos(elf());
    if (!rtos)
        fail(QStringLiteral("the program has no FreeRTOS, ThreadX, RTX5 or Zephyr, or was built without debug information for it"));
    Watcher reader;
    for (int i = 0; i < 60; i++) { // each round finds what the next one has to look at
        std::vector<uint32_t> words;
        rtos->addWords(words);
        reader.request(std::move(words));
        call([&](Memory &m, RunControl &) { reader.finish(m); });
        if (const auto s = reader.take())
            rtos->update(*s);
        const auto &all = rtos->tasks();
        if (rtos->complete() && i > 3 && (!stacks || std::all_of(all.begin(), all.end(), [](const auto &t) { return t.stackPeak || !t.stackSize; })))
            break;
        wait(1);
    }
    if (!rtos->doubt().empty())
        fail(QStringLiteral("the tasks cannot be read: %1").arg(QString::fromStdString(rtos->doubt())));
    if (!rtos->started())
        fail(QStringLiteral("the scheduler has not been started yet"));
    return rtos;
}

QJsonValue ScriptHost::tasks()
{
    const auto rtos = readTasks(true);
    QJsonArray all;
    for (const auto &t : rtos->tasks()) {
        const char *state = "";
        switch (t.state) {
        case RtosTask::State::Running: state = "running"; break;
        case RtosTask::State::Ready: state = "ready"; break;
        case RtosTask::State::Blocked: state = "blocked"; break;
        case RtosTask::State::Suspended: state = "suspended"; break;
        case RtosTask::State::Deleted: state = "deleted"; break;
        }
        const auto known = [](const std::optional<uint32_t> &v) { return v ? QJsonValue(qint64(*v)) : QJsonValue(); };
        all.append(QJsonObject{{"name", QString::fromStdString(t.name)}, {"state", state}, {"idle", t.idle}, {"priority", t.id ? QJsonValue(qint64(t.priority)) : QJsonValue()},
                               {"waiting_for", QString::fromStdString(t.waitingFor)}, {"stack_size", known(t.stackSize)}, {"stack_peak", known(t.stackPeak)}});
    }
    return all;
}

QJsonObject ScriptHost::loadOf(const Recording &rec)
{
    const bool interruptible = rec.inputs.back().address == 0xE000ED04; // the last one is of the interrupts then
    const size_t count = rec.data[0].size(), cores = rec.inputs.size() - interruptible;
    std::vector<double> rows;
    rows.reserve(rec.data.size() * count);
    for (size_t i = 0; i < count; i++)
        for (const auto &column : rec.data)
            rows.push_back(column[i]);
    // The register is of the core that we are connected to.
    if (interruptible)
        markInterrupts(rec.inputs, rows, rec.inputs[cores > 1 ? std::min<size_t>(m_sampler.core(), cores - 1) : 0], rec.inputs[cores]);
    History history(std::bit_ceil(std::max<size_t>(count, 2)));
    history.setVariables({rec.inputs.begin(), rec.inputs.begin() + ptrdiff_t(cores)});
    history.append(rec.inputs, rows);
    const auto load = count ? taskLoad(history, rec.data[0].front(), rec.data[0].back()) : std::map<uint32_t, double>();
    if (load.empty())
        fail(QStringLiteral("the core did not run, so there is no load"));
    // Now, as there may be new ones. One that just goes from one of the kernel's lists to another is in neither, so look again for what is missing.
    // Those that were deleted meanwhile stay unknown.
    std::map<uint32_t, std::pair<std::string, bool>> known; // name, and whether it is idle
    for (int tries = 0; tries < 4; tries++) {
        const auto rtos = readTasks(false);
        for (const auto &t : rtos->tasks())
            known.try_emplace(t.id, t.name, t.idle);
        if (std::ranges::all_of(load, [&](const auto &l) { return !l.first || isInterrupt(l.first) || known.contains(l.first); }))
            break;
    }
    QJsonArray tasks;
    QJsonObject interrupts;
    for (const auto &[id, share] : load) {
        if (isInterrupt(id)) {
            interrupts[QString::number(id)] = share;
            continue;
        }
        const auto t = known.find(id);
        const bool there = t != known.end();
        tasks.append(QJsonObject{{"name", there ? QString::fromStdString(t->second.first) : !id ? QStringLiteral("(none)") : QStringLiteral("0x%1").arg(id, 8, 16, QLatin1Char('0'))},
                                 {"idle", there && t->second.second}, {"share", share}});
    }
    return {{"tasks", tasks}, {"interrupts", interrupts}};
}

QJsonValue ScriptHost::value(const Node &n, const Bytes &bytes, uint32_t start) const
{
    const Program &p = elf();
    const TypeInfo &t = p.types[size_t(n.type)];
    using Kind = TypeInfo::Kind;
    using Encoding = TypeInfo::Encoding;
    const uint32_t at = n.address - start;
    if (t.kind == Kind::Scalar || t.kind == Kind::Wide) {
        const uint32_t size = n.bitSize ? uint32_t(n.bitOffset + n.bitSize + 7) / 8 : t.size;
        const unsigned bits = n.bitSize ? n.bitSize : 8 * size;
        uint64_t raw = littleEndian(bytes, at, size) >> n.bitOffset;
        const uint64_t mask = bits >= 64 ? ~uint64_t(0) : (uint64_t(1) << bits) - 1;
        raw &= mask;
        if (t.encoding == Encoding::Float)
            return number(size == 8 ? std::bit_cast<double>(raw) : double(std::bit_cast<float>(uint32_t(raw))));
        for (const auto &e : t.enumerators)
            if ((uint64_t(e.value) & mask) == raw)
                return QString::fromStdString(e.name);
        if (t.encoding == Encoding::Bool)
            return raw != 0;
        if (t.encoding == Encoding::Signed && bits < 64 && (raw >> (bits - 1) & 1))
            raw |= ~mask;
        return t.encoding == Encoding::Signed ? QJsonValue(qint64(raw)) : number(raw);
    }
    if (t.kind == Kind::Array) {
        const TypeInfo &of = p.types[size_t(t.element)];
        if (of.kind == Kind::Scalar && of.encoding == Encoding::Char) {
            QByteArray s;
            for (uint32_t i = 0; i < t.count; i++) {
                const auto c = char(littleEndian(bytes, at + i, 1));
                if (!c)
                    break;
                s += c;
            }
            return QString::fromLatin1(s);
        }
        QJsonArray all;
        for (uint32_t i = 0; i < t.count; i++)
            all.append(value(p.child(n, i), bytes, start));
        return all;
    }
    if (t.kind == Kind::Struct) {
        QJsonObject all;
        int active = -1;
        if (!t.variants.empty()) {
            active = t.variant(littleEndian(bytes, at + t.tagOffset, t.tagSize));
            all["variant"] = active < 0 ? QString() : QString::fromStdString(t.variants[size_t(active)].name);
        }
        for (uint32_t i = 0; i < p.childCount(n); i++)
            if (const int variant = i < t.members.size() ? t.members[i].variant : -1; variant < 0 || variant == active) {
                const Node child = p.child(n, i);
                all[QString::fromStdString(child.label)] = value(child, bytes, start);
            }
        return all;
    }
    return {};
}

void ScriptHost::edits(const Node &n, const QJsonValue &v, std::vector<Edit> &all) const
{
    const Program &p = elf();
    const TypeInfo &t = p.types[size_t(n.type)];
    const QString name = QString::fromStdString(n.path);
    if (v.isObject() && !v.toObject().contains(QLatin1String("$float")) && !v.toObject().contains(QLatin1String("$int"))) {
        const QJsonObject o = v.toObject();
        for (auto it = o.begin(); it != o.end(); ++it) {
            std::optional<Node> member;
            for (uint32_t i = 0; i < p.childCount(n) && !member && t.kind == TypeInfo::Kind::Struct; i++)
                if (Node c = p.child(n, i); QString::fromStdString(c.label) == it.key())
                    member = std::move(c);
            if (!member)
                fail(QStringLiteral("\"%1\" has no member \"%2\"").arg(name, it.key()));
            edits(*member, it.value(), all);
        }
        return;
    }
    if (v.isArray()) {
        const QJsonArray a = v.toArray();
        if (t.kind != TypeInfo::Kind::Array || uint32_t(a.size()) != t.count)
            fail(QStringLiteral("\"%1\" is not an array of %2").arg(name).arg(a.size()));
        for (uint32_t i = 0; i < t.count; i++)
            edits(p.child(n, i), a[qsizetype(i)], all);
        return;
    }
    if (!isEditable(p, n))
        fail(QStringLiteral("\"%1\" cannot be changed: it is not a number in RAM").arg(name));
    QString text;
    const bool isFloat = t.encoding == TypeInfo::Encoding::Float;
    if (v.isBool())
        text = t.encoding == TypeInfo::Encoding::Bool ? (v.toBool() ? "true" : "false") : (v.toBool() ? "1" : "0");
    else if (v.isObject())
        text = v.toObject().begin().value().toString();
    else if (v.isDouble() && !isFloat && v.toDouble() == std::floor(v.toDouble()) && std::abs(v.toDouble()) < 9e18)
        text = QString::number(v.toInteger(qint64(v.toDouble())));
    else if (v.isDouble())
        text = QString::number(v.toDouble(), 'g', 17);
    else
        text = v.toString();
    try {
        all.push_back(parseValue(p, n, text.toStdString()));
    } catch (const std::exception &e) {
        fail(QStringLiteral("%1: %2").arg(name, QString::fromUtf8(e.what())));
    }
}

void ScriptHost::wait(int milliseconds)
{
    if (m_gone)
        throw ScriptError("error", QStringLiteral("nobody is waiting for this any more"));
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
    idle();
}

void ScriptHost::idle()
{
    if (!m_open)
        return;
    takeSamples();
    takeEvents();
    takeWrites();
    if (m_text && Clock::now() - m_lastText > std::chrono::milliseconds(50) && m_sampler.status().state == State::Running) {
        try {
            takeRtt();
        } catch (const std::exception &) { // the next request says so
        }
    }
}
