// Runs the same checks over any kind of connection, against the board running the PoC
// program. Usage: link_test POC_ELF probe|raw|jlink|fake|loop|reset|HOST:PORT...
//   raw   the bit-level SWD engine that J-Links use, with a CMSIS-DAP probe shifting the bits
//   fake  our J-Link code, to an imitation of one, with a CMSIS-DAP probe shifting the bits
//   reset resets the board, after which the PoC program has to be loaded again
//   loop  our GDB client, through our GDB server, to a CMSIS-DAP probe
#include "probe/cmsis_dap.h"
#include "probe/core_debug.h"
#include "probe/gdb_server.h"
#include "probe/mem_ap.h"
#include "probe/source_lines.h"
#include "probe/swd_bits.h"
#include "tests/fake_jlink.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

using namespace probe;
using Clock = std::chrono::steady_clock;

static int failures = 0;
#define CHECK(x) ((x) ? void(std::printf("ok    %s\n", #x)) : void((std::printf("FAIL  %s\n", #x), failures++)))

static void pause(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
static double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

template <typename F> static bool throws(F f)
{
    try {
        f();
    } catch (const std::exception &e) {
        std::printf("      (%s)\n", e.what());
        return true;
    }
    return false;
}

// Shifts raw bits with DAP_SWD_Sequence, as a stand-in for a J-Link.
class BitsOverDap final : public SwdBits {
public:
    BitsOverDap()
    {
        const uint8_t connect[] = {0x02, 1};
        m_dap.command(connect);
    }
    const std::string &name() const override { return m_dap.name(); }
    unsigned refused = 0; // answers other than OK
    void holdReset(bool on) override { m_dap.holdReset(on); }
    void setSpeed(uint32_t hz) override { m_dap.setClock(hz); }
    Bytes shift(const Bytes &drive, const Bytes &out, size_t bits) override
    {
        struct Run { size_t at, n; bool driven; };
        const auto bit = [](const Bytes &b, size_t i) { return b[i / 8] >> (i % 8) & 1; };
        std::vector<Run> runs;
        for (size_t i = 0; i < bits; i++) {
            const bool driven = bit(drive, i);
            if (runs.empty() || runs.back().driven != driven || runs.back().n == 64)
                runs.push_back({i, 0, driven});
            runs.back().n++;
        }
        std::vector<Bytes> packets;
        std::vector<std::vector<Run>> inputs;
        size_t reply = 0;
        for (const Run &r : runs) {
            const size_t bytes = (r.n + 7) / 8;
            if (packets.empty() || packets.back().size() + 1 + bytes >= m_dap.packetSize() || reply + bytes >= m_dap.packetSize() ||
                packets.back()[1] == 255) {
                packets.push_back({0x1D, 0});
                inputs.emplace_back();
                reply = 2;
            }
            packets.back()[1]++;
            packets.back().push_back(uint8_t((r.n & 63) | (r.driven ? 0 : 0x80)));
            if (r.driven) {
                Bytes data(bytes);
                for (size_t i = 0; i < r.n; i++)
                    data[i / 8] = uint8_t(data[i / 8] | bit(out, r.at + i) << (i % 8));
                packets.back().insert(packets.back().end(), data.begin(), data.end());
            } else {
                inputs.back().push_back(r);
                reply += bytes;
            }
        }
        Bytes in = out;
        const auto replies = m_dap.commands(packets);
        for (size_t p = 0; p < replies.size(); p++) {
            if (replies[p][1] != 0)
                throw std::runtime_error("the probe refused DAP_SWD_Sequence");
            size_t at = 2;
            for (const Run &r : inputs[p]) {
                for (size_t i = 0; i < r.n; i++) {
                    const size_t k = r.at + i;
                    in[k / 8] = uint8_t((in[k / 8] & ~(1u << (k % 8))) | unsigned(bit(replies[p], 8 * at + i)) << (k % 8));
                }
                refused += (bit(in, r.at + 1) | bit(in, r.at + 2) << 1 | bit(in, r.at + 3) << 2) != 1;
                at += (r.n + 7) / 8;
            }
        }
        return in;
    }

private:
    CmsisDap m_dap;
};

class RawConnection final : public Connection {
public:
    std::string name() const override { return "raw SWD bits"; }
    Memory &memory() override { return m_memory; }
    RunControl &core() override { return m_core; }
    BitsOverDap m_bits;

private:
    MemAp m_memory{m_bits, 8'000'000};
    CoreDebug m_core{m_memory};
};

static void check(Connection &c, const Program &p, const SourceLines &lines)
{
    using State = RunControl::State;
    using Reason = RunControl::Reason;
    Memory &m = c.memory();
    RunControl &core = c.core();
    const uint32_t counter = p.find("g_counter")->address, low = p.find("g_motor.low_byte")->address,
                   scratch = p.find("g_history[100]")->address;
    std::printf("--- %s\n", c.name().c_str());
    if (!c.liveReads()) { // allowed, but then only a halted core can be asked anything
        std::printf("      no memory access while the core runs\n");
        core.halt();
    }
    const uint32_t first = m.read32(counter);
    if (c.liveReads()) {
        // Memory, while the core runs.
        const auto t0 = Clock::now();
        const uint32_t n0 = m.read32(counter);
        pause(300);
        const double ticks = m.read32(counter) - n0, expected = since(t0) * 10000;
        CHECK(std::abs(ticks / expected - 1) < 0.1);
        std::vector<uint32_t> code(1500);
        const Memory::Op block{p.codeAddress, uint32_t(p.code.size())};
        CHECK(m.batch({&block, 1}) == p.code);
        const Bytes odd = m.readBytes(p.codeAddress + 3, 1001);
        CHECK(std::memcmp(odd.data(), reinterpret_cast<const uint8_t *>(p.code.data()) + 3, std::min<size_t>(1001, 4 * p.code.size() - 3)) == 0);
        {
            size_t samples = 0, backwards = 0;
            uint32_t last = 0;
            const uint32_t addresses[] = {0xE0001004, counter};
            const auto start = Clock::now();
            m.repeat(addresses, [&](std::span<const uint32_t> w) {
                for (size_t i = 1; i < w.size(); i += 2, samples++) {
                    backwards += w[i] < last;
                    last = w[i];
                }
                return since(start) < 0.5;
            });
            std::printf("      %.0f samples/s\n", double(samples) / since(start));
            CHECK(samples > 10 && backwards == 0);
        }
        {
            // The clock against itself, as the values in between are worked out.
            size_t samples = 0, backwards = 0;
            std::vector<uint32_t> off;
            uint32_t last = m.read32(0xE0001004);
            const uint32_t from = last, clock = 0xE0001004, apart[] = {clock, counter};
            const auto start = Clock::now();
            for (const size_t words : {1, 2})
                m.repeatTimed(clock, std::span(apart, words), [&](std::span<const uint32_t> w) {
                    for (size_t i = 0; i < w.size(); i += words + 1, samples++) {
                        backwards += int32_t(w[i] - last) < 0;
                        last = w[i];
                        off.push_back(uint32_t(std::abs(int32_t(w[i + 1] - w[i]))));
                    }
                    return since(start) < 0.25 * double(words);
                });
            const double took = since(start), rate = double(samples) / took;
            std::ranges::sort(off);
            const double most = double(off.at(off.size() * 98 / 100)) / (double(last - from) / took) * 1e6;
            std::printf("      %.0f samples/s with their times, which are right to %.1f us for 98%% of them\n", rate, most);
            CHECK(samples > 10 && backwards == 0 && (rate < 10000 || most < 12));
            CHECK(m.read32(p.codeAddress + 4) == p.code[1]); // addresses move on again
            const Memory::Op after{p.codeAddress, 4};
            CHECK(m.batch({&after, 1}) == std::vector(p.code.begin(), p.code.begin() + 4));
        }
        {
            // The same, with other words read in between, one of which cannot be.
            const uint32_t addresses[] = {0xE0001004, counter};
            Watcher watcher;
            size_t samples = 0, rounds = 0, wrong = 0, bad = 0, returns = 0;
            uint32_t last = 0;
            const auto start = Clock::now();
            while (since(start) < 0.7) {
                m.repeat(addresses, [&](std::span<const uint32_t> w) {
                    for (size_t i = 1; i < w.size(); i += 2, samples++) {
                        wrong += w[i] < last;
                        last = w[i];
                    }
                    if (const auto s = watcher.take()) {
                        uint32_t words[8];
                        rounds++;
                        wrong += s->read(p.codeAddress, 32, reinterpret_cast<uint8_t *>(words)) != Snapshot::Result::Ok ||
                                 std::memcmp(words, p.code.data(), 32) != 0;
                        bad += s->read(0x70000000, 4, reinterpret_cast<uint8_t *>(words)) == Snapshot::Result::Failed;
                    }
                    if (!watcher.busy()) {
                        std::vector<uint32_t> want;
                        for (uint32_t i = 0; i < 8; i++)
                            want.push_back(p.codeAddress + 4 * i);
                        if (rounds % 2)
                            want.push_back(0x70000000);
                        watcher.request(want);
                    }
                    return since(start) < 0.7;
                }, false, &watcher);
                returns++;
            }
            std::printf("      %.0f samples/s with %zu rounds in between, %zu of them with a bad address\n",
                        double(samples) / since(start), rounds, bad);
            CHECK(rounds > 1 && wrong == 0 && returns < rounds + 3);
        }
        // OpenOCD hides failed reads unless told not to.
        if (!throws([&] { m.read32(0x70000000); }))
            std::printf("      reading a bad address gives no error here\n");
        m.clearErrors();
    }
    CHECK(m.read32(counter) >= first);

    // Run control.
    core.resume();
    pause(50);
    core.halt();
    CHECK(core.state() == State::Halted && core.reason() == Reason::Request);
    const uint32_t held = m.read32(counter);
    pause(30);
    CHECK(m.read32(counter) == held);

    Bytes pattern(777);
    for (size_t i = 0; i < pattern.size(); i++)
        pattern[i] = uint8_t(i * 7 + 1);
    const Bytes before = m.readBytes(scratch, 800);
    m.writeBytes(scratch + 1, pattern);
    CHECK(m.readBytes(scratch + 1, 777) == pattern);
    CHECK(m.readBytes(scratch, 1)[0] == before[0] && m.readBytes(scratch + 778, 1)[0] == before[778]);
    m.writeBytes(scratch, before);

    const uint32_t r5 = core.readRegister(5);
    core.writeRegister(5, 0x12345678);
    CHECK(core.readRegister(5) == 0x12345678);
    core.writeRegister(5, r5);
    CHECK(core.hasFpu());
    const uint32_t s3 = core.readRegister(67);
    core.writeRegister(67, 0x3F800000);
    CHECK(core.readRegister(67) == 0x3F800000);
    core.writeRegister(67, s3);
    const uint8_t some[] = {0, 5, 13, 15, 16, 20, 64, 67, 95};
    const auto together = core.readRegisters(some);
    bool same = true;
    for (size_t i = 0; i < std::size(some); i++)
        same &= together[i] == core.readRegister(some[i]);
    CHECK(same);
    const uint32_t control = core.readRegister(20);
    core.writeRegister(20, control);
    CHECK(core.readRegister(20) == control);

    const uint32_t pc = core.readRegister(15);
    core.step();
    CHECK(core.state() == State::Halted && core.reason() == Reason::Step);
    std::printf("      stepped 0x%08x -> 0x%08x, %s line %d\n", pc, core.readRegister(15),
                lines.find(core.readRegister(15)).function.c_str(), lines.find(core.readRegister(15)).line);

    // The interrupt handler runs at 10 kHz. Its address is in the vector table.
    const uint32_t handler = m.read32(m.read32(0xE000ED08) + 15 * 4) & ~1u;
    CHECK(lines.find(handler).function == "SysTick_Handler");
    core.setBreakpoint(handler);
    for (int i = 0; i < 3; i++) {
        const uint32_t n = m.read32(counter);
        core.resume();
        for (int k = 0; k < 100 && core.state() != State::Halted; k++)
            pause(5);
        if (core.state() != State::Halted || core.reason() != Reason::Breakpoint || core.readRegister(15) != handler ||
            (i > 0 && m.read32(counter) != n + 1))
            std::printf("FAIL  breakpoint, round %d: pc 0x%08x, reason %d\n", i, core.readRegister(15), int(core.reason())), failures++;
    }
    core.clearBreakpoint(handler);
    core.setWatchpoint(low, 1, RunControl::Access::Write);
    core.resume();
    for (int k = 0; k < 100 && core.state() != State::Halted; k++)
        pause(5);
    uint32_t hit = 0;
    CHECK(core.state() == State::Halted && core.reason(&hit) == Reason::Watchpoint);
    CHECK(hit == low);
    CHECK(throws([&] { for (uint32_t i = 0; i < 40; i++) core.setBreakpoint(p.codeAddress + 0x100 + 4 * i); }));
    const uint32_t n1 = m.read32(counter);
    core.detach();
    CHECK(core.state() != State::Halted);
    pause(100);
    if (!c.liveReads())
        core.halt();
    CHECK(m.read32(counter) > n1 + 500);
    core.detach();
}

int main(int argc, char **argv)
{
    if (argc < 3)
        return std::puts("usage: link_test POC_ELF probe|raw|jlink|fake|loop|reset|HOST:PORT..."), 2;
    const Program program = readProgram(argv[1]);
    const SourceLines lines(argv[1]);
    for (int i = 2; i < argc; i++) {
        const std::string what = argv[i];
        try {
            if (what == "raw") {
                RawConnection c;
                const unsigned start = c.m_bits.refused;
                check(c, program, lines);
                std::printf("      %u transfers were not accepted at once\n", c.m_bits.refused - start);
            } else if (what == "fake") {
                BitsOverDap bits;
                FakeJLink fake;
                fake.shift = [&](const Bytes &drive, const Bytes &out, size_t n) { return bits.shift(drive, out, n); };
                fake.speed = [&](uint32_t khz) { bits.setSpeed(khz * 1000); };
                fake.reset = [&](bool on) { bits.holdReset(on); };
                fakeJLinks = {&fake};
                Endpoint e;
                e.kind = Endpoint::Kind::JLink;
                {
                    const auto c = connect(e);
                    CHECK(c->name() == "J-Link 12345678");
                    check(*c, program, lines);
                }
                fakeJLinks = {};
                std::printf("      %zu transfers of up to %zu bits\n", fake.transfers, fake.largest);
                for (const auto &complaint : fake.complaints)
                    std::printf("      %s\n", complaint.c_str());
                CHECK(fake.complaints.empty() && fake.opened == 0);
            } else if (what == "leave") { // halted, over the end of a connection
                uint32_t pc = 0, n = 0;
                {
                    const auto c = connect({});
                    c->core().halt();
                    c->core().catchFaults(true);
                    c->core().setBreakpoint(program.codeAddress + 0x100);
                    pc = c->core().readRegister(15);
                    n = c->memory().read32(program.find("g_counter")->address);
                    c->core().leaveHalted();
                }
                int right = 0;
                for (int k = 0; k < 5; k++) { // whoever sees the connection first has to see this too, or lets it run
                    LiveSampler sampler;
                    sampler.start({});
                    LiveSampler::Status status;
                    while ((status = sampler.status()).state == LiveSampler::State::Connecting)
                        std::this_thread::yield();
                    right += status.state == LiveSampler::State::Running && status.core == RunControl::State::Halted && status.pc == pc;
                    sampler.stop(true);
                }
                CHECK(right == 5);
                pause(500);
                {
                    const auto c = connect({});
                    CHECK(c->core().state() == RunControl::State::Halted && c->core().readRegister(15) == pc);
                    CHECK(c->memory().read32(program.find("g_counter")->address) == n);
                    CHECK((c->memory().read32(0xE000EDFC) & 0x7F1) == 0); // DEMCR: catches no faults
                    c->core().detach();
                }
                pause(100);
                CHECK(connect({})->memory().read32(program.find("g_counter")->address) > n);
            } else if (what == "loop") {
                LiveSampler sampler;
                sampler.setVariables({*program.find("g_counter")});
                sampler.start({});
                while (sampler.status().state == LiveSampler::State::Connecting)
                    pause(10);
                GdbServer server(sampler, 0);
                check(*connect({Endpoint::Kind::GdbServer, {}, 0, "localhost", server.port()}), program, lines);
                size_t samples = 0;
                for (const auto &b : sampler.poll())
                    samples += b.rows.size() / 2;
                std::printf("      %zu samples were taken underneath\n", samples);
                CHECK(samples > 1000);
            } else if (what == "reset") {
                const auto c = connect({});
                c->core().reset(true);
                CHECK(c->core().state() == RunControl::State::Halted);
                std::printf("      stopped at 0x%08x\n", c->core().readRegister(15));
                c->core().reset(false);
                CHECK(c->core().state() != RunControl::State::Halted);
            } else if (what == "probe" || what == "jlink") {
                Endpoint e;
                e.kind = what == "jlink" ? Endpoint::Kind::JLink : Endpoint::Kind::CmsisDap;
                check(*connect(e), program, lines);
            } else {
                const size_t colon = what.rfind(':');
                check(*connect({Endpoint::Kind::GdbServer, {}, 0, what.substr(0, colon),
                                uint16_t(std::stoi(what.substr(colon + 1)))}), program, lines);
            }
        } catch (const std::exception &e) {
            std::printf("FAIL  %s: %s\n", what.c_str(), e.what());
            failures++;
        }
    }
    std::printf("%d failure(s)\n", failures);
    return failures != 0;
}
