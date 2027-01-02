#include "app/instructions.h"
#include "probe/faults.h"
#include "app/gdb_session.h"
#include "app/mi.h"
#include "app/csv.h"
#include "app/cpu_panel.h"
#include "app/event_log.h"
#include "app/plot_widget.h"
#include "app/recording.h"
#include "app/expression.h"
#include "app/history.h"
#include "app/packs.h"
#include "app/path_map.h"
#include "app/registers.h"
#include "app/zip_file.h"
#include "app/task_load.h"
#include "app/spectrum.h"
#include "probe/code_exits.h"
#include "probe/code_index.h"
#include "probe/core_file.h"
#include "probe/definitions.h"
#include "probe/flash.h"
#include "probe/gdb_remote.h"
#include "probe/rsp.h"
#include "probe/rtt.h"
#include "probe/elf_symbols.h"
#include "probe/live_sampler.h"
#include "probe/log.h"
#include "probe/mem_ap.h"
#include "probe/swd_bits.h"
#include "probe/source_lines.h"
#include "probe/swo.h"
#include "app/profile.h"
#include "probe/stages.h"
#include "probe/rtos.h"
#include "probe/saved_context.h"
#include "probe/stream.h"
#include "probe/values.h"
#include "probe/variables.h"
#include "probe/watcher.h"
#include "probe/pause.h"
#include "probe/tcp_socket.h"
#include "tests/fake_gdb_server.h"

#include <QBuffer>
#include <QElapsedTimer>
#include <QDir>
#include <QTemporaryDir>
#include <QTest>
#include <map>
#include <set>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <numbers>
#include <random>
#include <thread>
#ifdef _WIN32
#include <winsock2.h>
#include <mstcpip.h>
#undef near
#undef far
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
static int closesocket(int s) { return close(s); }
#endif

using probe::decodeWord;
using probe::Type;
using probe::Variable;

// A chip with flash that behaves: it can only be erased by the sector, and writing only clears
// bits. It pretends to run the flash routines.
struct FakeChip final : probe::Memory, probe::RunControl {
    probe::FlashAlgorithm a;
    std::vector<uint8_t> flash = std::vector<uint8_t>(0x20000, 0xFF), ram = std::vector<uint8_t>(0x8000);
    std::map<uint8_t, uint32_t> r;
    std::set<uint32_t> breakpoints;
    std::vector<std::string> calls;
    bool halted = false;
    uint32_t failAt = 0, hangAt = 0; // addresses
    probe::FlashServer *server = nullptr;
    probe::FlashServer *flashServer() override { return server; }
    bool deaf = false, restless = false; // the RAM: keeps what it had, or changes by itself
    uint32_t vtor = 0;
    int resetCount = 0;

    uint8_t &at(uint32_t x)
    {
        if (x >= a.start && x - a.start < flash.size())
            return flash[x - a.start];
        if (x >= 0x20000000 && x - 0x20000000 < ram.size())
            return ram[x - 0x20000000];
        throw std::runtime_error("no memory there");
    }
    std::vector<uint32_t> batch(std::span<const Op> ops) override
    {
        std::vector<uint32_t> words;
        for (const Op &op : ops)
            for (uint32_t x = op.address; x != op.address + 4 * op.words; x += 4)
                words.push_back(x >= 0xE0000000 ? 0 : at(x) | at(x + 1) << 8 | at(x + 2) << 16 | uint32_t(at(x + 3)) << 24);
        return words;
    }
    void repeat(std::span<const uint32_t>, const std::function<bool(std::span<const uint32_t>)> &, bool, Errands *) override { }
    probe::Bytes readBytes(uint32_t x, uint32_t n) override
    {
        probe::Bytes b;
        if (restless)
            ram[4]++;
        for (uint32_t i = 0; i < n; i++)
            b.push_back(at(x + i));
        return b;
    }
    void writeBytes(uint32_t x, std::span<const uint8_t> data) override
    {
        for (const uint8_t b : data) {
            if (x < 0x20000000)
                throw std::runtime_error("flash cannot be written like that");
            if (!deaf)
                at(x) = b;
            x++;
        }
    }
    void write32(uint32_t x, uint32_t v) override 
    {
        if (x < 0xE0000000)
            throw std::runtime_error("unexpected write");
        if (x == 0xE000ED08)
            vtor = v;
    }

    State state() override { return halted ? State::Halted : State::Running; }
    Reason reason(uint32_t *) override { return Reason::Request; }
    void halt() override { halted = true; }
    void step() override { }
    void reset(bool stop) override { halted = stop; resetCount++; r.clear(); r[15] = 0x1000; }
    uint32_t readRegister(uint8_t n) override { return r[n]; }
    void writeRegister(uint8_t n, uint32_t v) override { r[n] = v; }
    bool hasFpu() override { return false; }
    void setBreakpoint(uint32_t x) override { breakpoints.insert(x); }
    void clearBreakpoint(uint32_t x) override { breakpoints.erase(x); }
    void setWatchpoint(uint32_t, uint32_t, Access) override { }
    void clearWatchpoint(uint32_t, uint32_t, Access) override { }
    void catchFaults(bool) override { }
    void leaveHalted() override { }
    void detach() override { }
    void resume() override
    {
        halted = false;
        const uint32_t code = a.ramStart + 8, f = r[15] - code;
        if (r[15] < code || f >= a.code.size()) {
            if (!breakpoints.empty()) {
                halted = true;
                r[15] = *breakpoints.begin();
            }
            return;
        }
        if (r[9] != code + a.staticBase || r[13] < code + a.code.size() + 256 || !std::equal(a.code.begin(), a.code.end(), ram.begin() + 8))
            throw std::runtime_error("the routines were not set up");
        if (hangAt && r[0] == hangAt)
            return;
        halted = true;
        const uint32_t x = r[0];
        r[15] = r[14] & ~1u;
        r[0] = failAt && x == failAt;
        if (r[0])
            return;
        if (f == a.eraseSector) {
            const uint32_t size = x - a.start < 0x4000 ? 0x1000 : 0x4000;
            if ((x - a.start) % size)
                throw std::runtime_error("not a sector");
            std::fill_n(flash.begin() + (x - a.start), size, 0xFF);
            calls.push_back("erase");
        } else if (f == a.programPage) {
            if (x % a.pageSize || r[1] != a.pageSize)
                throw std::runtime_error("not a page");
            for (uint32_t i = 0; i < r[1]; i++)
                flash[x - a.start + i] &= at(r[2] + i);
            calls.push_back("program");
        } else {
            calls.push_back((f == a.init ? "init" : "finish") + std::to_string(f == a.init ? r[2] : x));
        }
    }
};

// Memory of a program with a kernel, written by path.
struct Target {
    const probe::Program &p;
    std::map<uint32_t, uint32_t> memory;
    uint32_t at(const std::string &path) const
    {
        const auto n = p.node(path);
        if (!n)
            qFatal("no %s", path.c_str());
        return n->address;
    }
    void set(const std::string &path, uint32_t value) { memory[at(path)] = value; }
    // Puts these tasks in the list, and nothing else.
    void list(const std::string &name, const std::vector<int> &tasks, const char *item = "xStateListItem")
    {
        std::vector<uint32_t> ring{at(name + ".xListEnd")};
        for (const int t : tasks)
            ring.push_back(at("tcb[" + std::to_string(t) + "]." + item));
        for (size_t i = 0; i < ring.size(); i++) {
            memory[ring[i] + 4] = ring[(i + 1) % ring.size()];
            memory[ring[i] + 8] = ring[(i + ring.size() - 1) % ring.size()];
            if (i > 0)
                memory[ring[i] + 16] = at(name);
        }
    }
    void round(probe::Rtos &rtos) const
    {
        std::vector<uint32_t> words, values;
        rtos.addWords(words);
        std::sort(words.begin(), words.end());
        words.erase(std::unique(words.begin(), words.end()), words.end());
        for (const uint32_t w : words)
            values.push_back(memory.contains(w) ? memory.at(w) : 0);
        const std::vector<bool> ok(words.size(), true);
        rtos.update({std::move(words), std::move(values), ok});
    }
};

class UnitTest : public QObject {
    Q_OBJECT
private slots:
    void decode()
    {
        const uint32_t w = 0x80FF7F01;
        QCOMPARE(decodeWord({"", 0x100, Type::U8}, w), 1.0);
        QCOMPARE(decodeWord({"", 0x102, Type::I8}, w), -1.0);
        QCOMPARE(decodeWord({"", 0x102, Type::U16}, w), 33023.0);
        QCOMPARE(decodeWord({"", 0x102, Type::I16}, w), -32513.0);
        QCOMPARE(decodeWord({"", 0x100, Type::U32}, 0xFFFFFFFF), 4294967295.0);
        QCOMPARE(decodeWord({"", 0x100, Type::I32}, 0xFFFFFFFF), -1.0);
        QCOMPARE(decodeWord({"", 0x100, Type::F32}, 0x3FC00000), 1.5);
        QCOMPARE(decodeWord({"", 0x101, Type::U32, 4, 3}, 0x5000), 5.0);
        QCOMPARE(decodeWord({"", 0x101, Type::I32, 4, 3}, 0x5000), -3.0);
        QCOMPARE(decodeWord({"", 0x100, Type::U32, 0, 32}, 0xFFFFFFFF), 4294967295.0);
    }

    void thinner()
    {
        std::vector<double> all{};
        for (int i = 0; i < 100'000; i++) {
            all.push_back(i * 0.0001 + 1e-6);
            all.push_back(i);
            if (i >= 50'000 && i < 50'020) // a gap, and an odd number that is there for long
                all.back() = std::numeric_limits<double>::quiet_NaN();
        }
        auto rows = all;
        QCOMPARE(samplesToKeep(0, 95000, 1), 0); // that fits
        QCOMPARE(samplesToKeep(1000, 95000, 60), 1000);
        QVERIFY(samplesToKeep(0, 95000, 30) > 30000 && samplesToKeep(0, 95000, 30) * 30 < 1 << 20);
        QCOMPARE(samplesToKeep(0, 95000, 300), 17000);
        QCOMPARE(samplesToKeep(0, 17800, 300), 0);
        Thinner(0).thin(rows, 2);
        QCOMPARE(rows.size(), all.size());
        Thinner t(100);
        std::vector<double> kept;
        for (size_t at = 0; at < all.size(); at += 2 * 777) { // as it comes, in pieces
            std::vector<double> part(all.begin() + ptrdiff_t(at), all.begin() + ptrdiff_t(std::min(all.size(), at + 2 * 777)));
            t.thin(part, 2);
            kept.insert(kept.end(), part.begin(), part.end());
        }
        QCOMPARE(kept.size() / 2, 1001u);
        size_t gaps = 0;
        for (size_t i = 2; i < kept.size(); i += 2) {
            gaps += std::isnan(kept[i + 1]);
            QVERIFY(kept[i] > kept[i - 2] && kept[i] - kept[i - 2] < 0.0121);
            QVERIFY(std::isnan(kept[i + 1]) || std::abs(kept[i] - kept[i + 1] * 0.0001) < 2e-6); // each with its own time
        }
        QCOMPARE(gaps, 1u);
    }

    void wideWords()
    {
        // In between is another one, and one of 32 bits that is the first half of the first.
        const std::vector<Variable> vars{{"u", 0x108, Type::U64}, {"i", 0x100, Type::I64}, {"b", 0x105, Type::U8}, {"d", 0x110, Type::F64}, {"w", 0x108, Type::U32}};
        const probe::WordPlan plan(vars);
        QCOMPARE(plan.addresses(), (std::vector<uint32_t>{0x104, 0x10C, 0x100, 0x104, 0x108, 0x10C, 0x110, 0x114}));
        const auto d = std::bit_cast<uint64_t>(-0.1);
        const auto read = [&](size_t v, uint64_t before, uint64_t after, bool lowAfter) {
            const uint32_t low = uint32_t(lowAfter ? after : before), h0 = uint32_t(before >> 32), h1 = uint32_t(after >> 32);
            const uint32_t words[] = {h0, h0, low, h1, low, h1, uint32_t(d), uint32_t(d >> 32)};
            return plan.value(v, words);
        };
        QCOMPARE(read(3, 0, 0, true), -0.1);
        QCOMPARE(read(2, 0x3412ull << 32, 0x3412ull << 32, true), 0x34);
        QCOMPARE(read(4, 0x1234567800000007, 0x1234567800000007, true), 7.0);
        QCOMPARE(read(0, ~0ull, ~0ull, true), 18446744073709551616.0);
        // Counting up and down across a change of the high half, whenever the low one was read.
        for (const bool late : {false, true})
            for (const auto &[a, b] : std::vector<std::pair<int64_t, int64_t>>{{0xFFFFFFF0, 0x100000010}, {0x500000010, 0x4FFFFFFF0}, {-3, 5}, {5, -3}, {-0x100000001LL, -0xFFFFFFF0LL}, {7, 7}}) {
                QCOMPARE(read(1, uint64_t(a), uint64_t(b), late), double(late ? b : a));
                if (a > 0 && b > 0)
                    QCOMPARE(read(0, uint64_t(a), uint64_t(b), late), double(late ? b : a));
            }
    }

    void paths()
    {
        using probe::TypeInfo;
        probe::Program p;
        p.types = {{TypeInfo::Kind::Scalar, "int16_t", 2, Type::I16, {}},
                   {TypeInfo::Kind::Struct, "pt", 6, Type::U32, {{"x", 0, 0, 0, 0}, {"xy", 4, 0, 0, 0}}},
                   {TypeInfo::Kind::Array, "pt[4]", 24, Type::U32, {}, 1, 4},
                   {TypeInfo::Kind::Unsupported, "double", 8, Type::U32, {}},
                   {TypeInfo::Kind::Scalar, "uint32_t", 4, Type::U32, {}},
                   {TypeInfo::Kind::Wide, "double", 8, Type::U32, {}, -1, 0, TypeInfo::Encoding::Float},
                   {TypeInfo::Kind::Wide, "int64_t", 8, Type::U32, {}, -1, 0, TypeInfo::Encoding::Signed},
                   {TypeInfo::Kind::Wide, "uint64_t", 8, Type::U32, {}}};
        p.variables = {{"a", "a", 0x100, 2}, {"ab", "ab", 0x200, 0}, {"d", "d", 0x300, 3}, {"odd", "odd", 0x402, 4},
                       {"r", "r", 0x404, 5}, {"s", "s", 0x408, 6}, {"u", "u", 0x410, 7}, {"half", "half", 0x41A, 7}};
        QVERIFY(p.find("r")->type == Type::F64 && p.find("s")->type == Type::I64 && p.find("u")->type == Type::U64);
        QVERIFY(!p.find("r")->computed() && !p.find("half"));
        QCOMPARE(p.find("a[3].xy")->address, 0x100u + 18 + 4);
        QCOMPARE(p.find("a[3].xy")->name, std::string("a[3].xy"));
        QCOMPARE(p.find("ab")->address, 0x200u);
        for (const char *bad : {"", "a", "a[4].x", "a[1]", "a[1].z", "a[1", "a[].x", "a[1].x.y", "d", "odd", "abc"})
            QVERIFY2(!p.find(bad), bad);
    }

    void values()
    {
        using probe::TypeInfo;
        using Kind = TypeInfo::Kind;
        using Encoding = TypeInfo::Encoding;
        const auto number = [](const char *name, uint32_t size, Type type, Encoding e) {
            TypeInfo t;
            t.kind = size == 8 ? Kind::Wide : Kind::Scalar;
            t.name = name;
            t.size = size;
            t.scalar = type;
            t.encoding = e;
            return t;
        };
        probe::Program p;
        p.types = {number("i16", 2, Type::I16, Encoding::Signed), number("double", 8, Type::U32, Encoding::Float),
                   number("float", 4, Type::F32, Encoding::Float), number("bool", 1, Type::U8, Encoding::Bool),
                   number("char", 1, Type::U8, Encoding::Char), number("mode", 1, Type::I8, Encoding::Signed),
                   number("u32", 4, Type::U32, Encoding::Unsigned), number("i64", 8, Type::U32, Encoding::Signed),
                   number("char *", 4, Type::U32, Encoding::Pointer)};
        p.types[5].enumerators = {{"OFF", 0}, {"FAST", 2}, {"BAD", -1}};
        p.types[8].text = TypeInfo::Text::Terminated;
        p.segments = {{0x1000, 0x100, true}, {0x2000, 0x20, false}};
        TypeInfo rust; // enum E { None, Some(u32) }, and one without a value for its last case
        rust.kind = Kind::Struct;
        rust.size = 8;
        TypeInfo some = rust, none = rust;
        some.members = {{"__0", 4, 6, 0, 0}};
        rust.members = {{"None", 0, 9, 0, 0, 0}, {"Some", 0, 10, 0, 0, 1}};
        rust.variants = {{"None", 0}, {"Some", {}}};
        rust.tagSize = 4;
        p.types.insert(p.types.end(), {none, some, rust});

        std::vector<uint32_t> words, memory(0x1020 / 4);
        const auto poke = [&](uint32_t address, const auto &v) {
            std::memcpy(reinterpret_cast<uint8_t *>(memory.data()) + address - 0x1000, &v, sizeof v);
        };
        for (uint32_t i = 0; i < memory.size(); i++)
            words.push_back(0x1000 + 4 * i);
        const auto show = [&](const probe::Node &n, bool hex = false) {
            const auto f = formatValue(p, n, {words, memory, std::vector<bool>(words.size(), true)}, hex);
            return f.state == probe::Formatted::State::Ok ? f.text : f.state == probe::Formatted::State::Inactive ? "inactive" : "none";
        };
        const auto edit = [&](const probe::Node &n, const char *text) -> std::string {
            try {
                const auto e = parseValue(p, n, text);
                auto *b = reinterpret_cast<uint8_t *>(memory.data()) + e.address - 0x1000;
                for (size_t i = 0; i < e.data.size(); i++)
                    b[i] = uint8_t((b[i] & ~e.mask[i]) | (e.data[i] & e.mask[i]));
                return show(n);
            } catch (const std::invalid_argument &) {
                return "refused";
            }
        };
        const probe::Node i16{"a", "a", 0x1002, 0}, f64{"d", "d", 0x1008, 1}, f32{"f", "f", 0x1010, 2}, on{"b", "b", 0x1015, 3},
            c{"c", "c", 0x1016, 4}, mode{"m", "m", 0x1017, 5}, i64{"w", "w", 0x1018, 7}, bits{"s", "s", 0x1021, 0, 3, 6},
            text{"t", "t", 0x1024, 8}, e{"e", "e", 0x1030, 11}, constant{"k", "k", 0x2004, 0};
        QCOMPARE(edit(i16, "-300"), "-300");
        QCOMPARE(show(i16, true), "0xfed4");
        QCOMPARE(edit(i16, " 0xFFFF "), "-1");
        QCOMPARE(edit(i16, "-32768"), "-32768");
        QCOMPARE(memory[0], 0x80000000u); // its neighbour is as it was
        QCOMPARE(edit(f64, "0.1"), "0.1");
        QCOMPARE(edit(f32, "0.1"), "0.1");
        QCOMPARE(edit(f32, "-1e3"), "-1000");
        QCOMPARE(edit(f32, "nan"), "nan");
        QCOMPARE(edit(on, "true"), "true");
        QCOMPARE(edit(on, "0"), "false");
        QCOMPARE(edit(c, "'A'"), "65 'A'");
        QCOMPARE(edit(c, "66 'B'"), "66 'B'");
        QCOMPARE(edit(c, "10"), "10");
        QCOMPARE(edit(mode, "FAST"), "FAST (2)");
        QCOMPARE(show(mode, true), "FAST (0x02)");
        QCOMPARE(edit(mode, "BAD (-1)"), "BAD (-1)");
        QCOMPARE(edit(mode, "7"), "7");
        QCOMPARE(edit(i64, "-9223372036854775808"), "-9223372036854775808");
        QCOMPARE(edit(i64, "9223372036854775807"), "9223372036854775807");
        poke(0x1020, uint32_t(0xFFFFFFFF));
        QCOMPARE(edit(bits, "5"), "5");
        QCOMPARE(memory[8], (0xFFFFFFFFu & ~(0x3Fu << 11)) | 5u << 11);
        QCOMPARE(edit(bits, "-32"), "-32");
        for (const auto &[n, bad] : {std::pair(i16, "32768"), {i16, "-32769"}, {i16, "0x10000"}, {i16, ""}, {i16, "1.5"}, {i16, "-"},
                                     {i16, "0x"}, {i16, "1 2"}, {i16, "0x-1"}, {f32, "1e39"}, {f32, "x"}, {f32, ""}, {on, "2x"}, {mode, "FASTER"},
                                     {i64, "9223372036854775808"}, {bits, "32"}, {c, "-129"}, {e, "1"}})
            QVERIFY2(edit(n, bad) == "refused", bad);
        QVERIFY(isEditable(p, i16) && !isEditable(p, constant) && !isEditable(p, e));

        // A string takes a second look, and a stray pointer is not followed.
        poke(0x1024, uint32_t(0x1040));
        poke(0x1040, "hi\n\"x\"");
        QCOMPARE(show(text), "0x00001040 \"hi\\n\\\"x\\\"\"");
        poke(0x1024, uint32_t(0x40000000));
        QCOMPARE(show(text), "0x40000000");
        std::vector<uint32_t> asked;
        addWords(p, text, 0x40000000, asked);
        QCOMPARE(asked, std::vector<uint32_t>{0x1024});
        addWords(p, text, 0x10F8, asked); // no further than the program goes
        QCOMPARE(asked.back(), 0x10FCu);

        poke(0x1034, uint32_t(9));
        QCOMPARE(show(e), "None");
        QCOMPARE(show(p.child(p.child(e, 1), 0)), "inactive");
        poke(0x1030, uint32_t(3));
        QCOMPARE(show(e), "Some(9)");
        QCOMPARE(show(p.child(p.child(e, 1), 0)), "9");
        QCOMPARE(show(p.child(e, 0)), "inactive");
        // The payload can also be the number itself, as in Alloy.
        p.types[11].members[1] = {"Some", 4, 6, 0, 0, 1};
        QCOMPARE(show(e), "Some(9)");
    }

    void pointers()
    {
        using namespace probe;
        using Kind = TypeInfo::Kind;
        Program p;
        TypeInfo number{Kind::Scalar, "int", 4, Type::I32, {}}, pointer{Kind::Scalar, "item *", 4, Type::U32, {}}, item{Kind::Struct, "item", 12, Type::U32, {}};
        pointer.encoding = TypeInfo::Encoding::Pointer;
        pointer.pointee = 2;
        item.members = {{"next", 0, 1, 0, 0}, {"value", 4, 0, 0, 0}, {"count", 8, 3, 0, 0}};
        TypeInfo toNumber = pointer;
        toNumber.pointee = 0;
        p.types = {number, pointer, item, toNumber};
        p.variables = {{"first", "first", 0x20000000, 1}};
        p.segments = {{0x20000000, 0x40, true}};
        // A ring of two, at 0x10 and 0x20.
        std::map<uint32_t, uint32_t> memory{{0x20000000, 0x20000010}, {0x20000010, 0x20000020}, {0x20000014, 7}, {0x20000018, 0x20000014},
                                            {0x20000020, 0x20000010}, {0x20000024, 8}, {0x20000028, 0}};
        const auto look = [&](Node &n) -> std::string { // as the tree does, a few rounds
            for (int i = 0; i < 6; i++) {
                std::vector<uint32_t> words, values;
                addWords(p, n, 0, words);
                std::sort(words.begin(), words.end());
                words.erase(std::unique(words.begin(), words.end()), words.end());
                for (const uint32_t w : words)
                    values.push_back(memory.contains(w) ? memory[w] : 0xBAD);
                const std::vector<bool> ok(words.size(), true);
                const Snapshot s(words, values, ok);
                place(p, n, s);
                const auto f = formatValue(p, n, s, false);
                if (i == 5)
                    return f.state == Formatted::State::Ok ? f.text : f.state == Formatted::State::Inactive ? "nowhere" : "none";
            }
            return {};
        };
        const auto at = [&](const char *path) {
            const auto n = p.node(path);
            return n ? *n : Node{"missing", "", 0, 0};
        };
        auto value = at("first->value"), far = at("first->next->next->next->value"), count = at("first->count[0]"), none = at("first->next->count[0]");
        QVERIFY(value.via && !value.placed() && !p.scalar(value) && !p.find("first->value") && p.find("first"));
        QVERIFY(!p.node("first.value") && !p.node("first->nope") && !p.node("first->value->x") && !p.node("first-") && !isEditable(p, value));
        QCOMPARE(look(value), "7");
        QCOMPARE(value.address, 0x20000014u);
        QCOMPARE(look(far), "8");
        QCOMPARE(look(count), "7");
        QCOMPARE(look(none), "nowhere"); // null
        QVERIFY(isEditable(p, value) && parseValue(p, value, "9").address == 0x20000014 && !isEditable(p, none));
        // Nothing new is known: it stays.
        QVERIFY(place(p, value, Snapshot()) && value.address == 0x20000014);
        // The pointer moves, to a peripheral, and back.
        memory[0x20000000] = 0x20000020;
        QCOMPARE(look(value), "8");
        QCOMPARE(look(far), "7");
        memory[0x20000000] = 0x40000000;
        QCOMPARE(look(value), "nowhere");
        QCOMPARE(look(far), "nowhere");
        std::vector<uint32_t> words;
        addWords(p, far, 0, words);
        QCOMPARE(words, std::vector<uint32_t>{0x20000000});
        memory[0x20000000] = 0x20000010;
        QCOMPARE(look(far), "8");

        // From a real program, one of whose files only knows by name what the other has.
        const Program real = readProgram(TEST_DATA "/pointers/pointers.elf");
        QVERIFY(real.node("g_list->next->next->at.x") && real.node("g_list->owner->ticks") && real.node("g_list->other->secret"));
        QVERIFY(!real.node("g_list->nothing->x"));
    }

    void rustTypes()
    {
        using State = probe::Formatted::State;
        const auto p = probe::readProgram(TEST_DATA "/rust.elf");
        // Shows the node as if memory held `words` from the variable's start.
        const auto show = [&](const char *variable, const char *part, std::vector<uint32_t> values) -> std::string {
            const auto root = p.node(variable), n = p.node(std::string(variable) + part);
            if (!root || !n)
                return "missing";
            std::vector<uint32_t> words;
            for (size_t i = 0; i < values.size(); i++)
                words.push_back((root->address & ~3u) + uint32_t(4 * i));
            const std::vector<bool> ok(values.size(), true);
            const auto f = formatValue(p, *n, {words, std::move(values), ok}, false);
            return f.state == State::Ok ? f.text : f.state == State::Inactive ? "inactive" : "none";
        };
        QCOMPARE(show("rust::TARGET", "", {0, 7}), "None");
        QCOMPARE(show("rust::TARGET", "", {1, 7}), "Some(7)");
        QCOMPARE(show("rust::TARGET", ".Some.__0", {1, 7}), "7");
        QCOMPARE(show("rust::TARGET", ".Some.__0", {0, 7}), "inactive");
        const auto state = p.node("rust::STATE");
        QVERIFY(state && p.types[size_t(state->type)].variants.size() == 3);
        QVERIFY(p.find("rust::drive::MOTOR.gains.kp") && p.find("rust::STATE.Running.rpm"));
        const auto mode = p.node("rust::MODE");
        QVERIFY(mode);
        QCOMPARE(probe::choices(p, *mode), (std::vector<std::string>{"Off", "Slow", "Fast"}));
    }

    void tasks()
    {
        using State = probe::RtosTask::State;
        const auto p = probe::readProgram(TEST_DATA "/kernel.elf"); // by clang, unlike the other programs
        const auto rtos = probe::findRtos(p);
        QVERIFY(rtos != nullptr);
        QCOMPARE(probe::rtosInSymbols(TEST_DATA "/kernel.elf"), "FreeRTOS");
        QVERIFY(!probe::findRtos(probe::readProgram(TEST_DATA "/rust.elf")));
        Target t{p, {}};
        const char *const names[] = {"IDLE", "main", "late", "off"};
        for (int i = 0; i < 4; i++) {
            const std::string tcb = "tcb[" + std::to_string(i) + "]", stack = "stack[" + std::to_string(i) + "]";
            const uint32_t from = t.at(stack);
            t.set(tcb + ".pxStack", from);
            t.set(tcb + ".pxTopOfStack", from + 256 - 40);
            for (uint32_t a = 0; a < 256; a += 4)
                t.memory[from + a] = a < 256 - 80 ? 0xA5A5A5A5 : a;
            for (const char *item : {".xStateListItem", ".xEventListItem"})
                t.memory[t.at(tcb + item) + 12] = t.at(tcb);
            uint32_t name[2] = {};
            std::memcpy(name, names[i], strlen(names[i]));
            t.memory[t.at(tcb + ".pcTaskName")] = name[0];
            t.memory[t.at(tcb + ".pcTaskName") + 4] = name[1];
        }
        t.set("tcb[1].uxPriority", 2);
        t.set("tcb[1].uxBasePriority", 1);
        t.memory[t.at("stack[1]") + 40] = 7; // used once, with a gap after it that never was
        for (const char *list : {"pxReadyTasksLists[1]", "pxReadyTasksLists[2]"})
            t.list(list, {});
        t.list("pxReadyTasksLists[0]", {0});
        t.list("xDelayedTaskList1", {1});
        t.list("xDelayedTaskList2", {2}); // woken only after the tick count has wrapped
        t.list("xSuspendedTaskList", {3});
        t.set("pxDelayedTaskList", t.at("xDelayedTaskList1"));
        t.set("pxCurrentTCB", t.at("tcb[0]"));
        t.set("uxCurrentNumberOfTasks", 4);
        t.set("xTickCount", 0xFFFFFF00);
        t.set("tcb[1].xStateListItem.xItemValue", 0xFFFFFF10);
        t.set("tcb[2].xStateListItem.xItemValue", 0x20);

        t.round(*rtos);
        QVERIFY(!rtos->started() && rtos->tasks().empty());
        t.set("xSchedulerRunning", 1);
        for (int i = 0; i < 12; i++)
            t.round(*rtos);
        QVERIFY(rtos->started() && rtos->complete());
        QCOMPARE(rtos->tasks().size(), size_t(4));
        const auto &idle = rtos->tasks()[0], &main = rtos->tasks()[1], &late = rtos->tasks()[2], &off = rtos->tasks()[3];
        QVERIFY(idle.name == "IDLE" && idle.state == State::Running && !idle.stackUsed && idle.stackPeak == 80u);
        QVERIFY(main.state == State::Blocked && main.waitingFor == "delay" && main.ticksLeft == 0x10u);
        QVERIFY(main.priority == 2 && main.basePriority == 1 && main.stackSize == 256u && main.stackUsed == 40u);
        QCOMPARE(main.stackPeak.value_or(0), 256u - 40u); // in spite of the gap
        QCOMPARE(late.ticksLeft.value_or(0), 0x120u);
        QVERIFY(off.state == State::Suspended && off.waitingFor.empty() && !off.ticksLeft);

        // More stack gets used, and a notification is waited for. One task is gone.
        t.memory[t.at("stack[3]") + 256 - 84] = 1;
        t.memory[t.at("tcb[3].ucNotifyState")] = 1;
        t.list("xDelayedTaskList2", {});
        t.set("tcb[2].xStateListItem.pvOwner", 0);
        t.set("uxCurrentNumberOfTasks", 3);
        for (int i = 0; i < 3; i++)
            t.round(*rtos);
        QCOMPARE(rtos->tasks().size(), size_t(3));
        QVERIFY(rtos->tasks()[2].state == State::Blocked && rtos->tasks()[2].waitingFor == "notification");
        QCOMPARE(rtos->tasks()[2].stackPeak.value_or(0), 84u);

        // Halted while the kernel moves a task from one list to another, for as long as it takes.
        t.list("xDelayedTaskList1", {});
        t.set("tcb[1].xStateListItem.pxContainer", 0);
        for (int i = 0; i < 12; i++)
            t.round(*rtos);
        QVERIFY(rtos->complete() && rtos->tasks().size() == 3 && rtos->tasks()[1].name == "main" && rtos->tasks()[1].state == State::Ready);
        rtos->clear(); // now nothing leads to it
        for (int i = 0; i < 12; i++)
            t.round(*rtos);
        QVERIFY(!rtos->complete() && rtos->tasks().size() == 2 && rtos->count() == 3);
        rtos->clear();
        rtos->expect({t.at("tcb[0]"), t.at("tcb[1]"), t.at("tcb[2]"), 0x40000000, 3});
        for (int i = 0; i < 12; i++)
            t.round(*rtos);
        QVERIFY(rtos->complete() && rtos->tasks().size() == 3 && rtos->tasks()[1].name == "main");
        // But if it is not counted any more, it was deleted.
        t.set("uxCurrentNumberOfTasks", 2);
        for (int i = 0; i < 6; i++)
            t.round(*rtos);
        QCOMPARE(rtos->tasks().size(), size_t(2));
        t.set("uxCurrentNumberOfTasks", 3);

        // The tick count wraps, and the lists change places. This is not a reset.
        t.list("xDelayedTaskList1", {});
        t.list("xDelayedTaskList2", {1});
        t.set("pxDelayedTaskList", t.at("xDelayedTaskList2"));
        t.set("xTickCount", 5);
        t.set("tcb[1].xStateListItem.xItemValue", 25);
        for (int i = 0; i < 3; i++)
            t.round(*rtos);
        QCOMPARE(rtos->tasks()[1].ticksLeft.value_or(0), 20u);
    }

    void threads()
    {
        using State = probe::RtosTask::State;
        const auto p = probe::readProgram(TEST_DATA "/threadx.elf");

        const auto rtos = probe::findRtos(p);
        QVERIFY(rtos != nullptr);
        QCOMPARE(rtos->name(), "ThreadX");
        QCOMPARE(probe::rtosInSymbols(TEST_DATA "/threadx.elf"), "ThreadX");
        QVERIFY(rtos->lowIsUrgent());
        Target t{p, {}};
        const auto call = [&](const std::string &pointer, int slot, const char *name) {
            const uint32_t at = t.at("names[" + std::to_string(slot) + "]");
            uint32_t words[2] = {};
            std::memcpy(words, name, strlen(name));
            t.memory[at] = words[0];
            t.memory[at + 4] = words[1];
            t.set(pointer, at);
        };
        const char *const names[] = {"one", "two", "three", "four"};
        for (int i = 0; i < 4; i++) {
            const std::string at = "threads[" + std::to_string(i) + "]";
            const uint32_t stack = t.at("stack[" + std::to_string(i) + "]");
            call(at + ".tx_thread_name", i, names[i]);
            t.set(at + ".tx_thread_id", 0x54485244);
            t.set(at + ".tx_thread_stack_start", stack);
            t.set(at + ".tx_thread_stack_size", 256);
            t.set(at + ".tx_thread_stack_ptr", stack + 256 - 40);
            for (uint32_t a = 0; a < 256; a += 4)
                t.memory[stack + a] = a < 256 - 80 ? 0xEFEFEFEF : a;
            t.set(at + ".tx_thread_priority", 5);
            t.set(at + ".tx_thread_user_priority", 9);
            t.set(at + ".tx_thread_created_next", t.at("threads[" + std::to_string((i + 1) % 4) + "]"));
        }
        call("queue.tx_queue_name", 4, "orders");
        call("mutex.tx_mutex_name", 5, "lock");
        t.set("mutex.tx_mutex_owner", t.at("threads[0]"));
        const uint32_t wheel = t.at("_tx_timer_list");
        t.set("_tx_timer_current_ptr", wheel + 4 * 30);
        t.set("threads[1].tx_thread_state", 4); // asleep, and its list comes after the end of the ring
        t.set("threads[1].tx_thread_timer.tx_timer_internal_list_head", wheel + 4 * 2);
        t.set("threads[1].tx_thread_timer.tx_timer_internal_remaining_ticks", 100);
        t.set("threads[2].tx_thread_state", 5);
        t.set("threads[2].tx_thread_suspend_control_block", t.at("queue"));
        t.set("threads[3].tx_thread_state", 13);
        t.set("threads[3].tx_thread_suspend_control_block", t.at("mutex"));
        t.set("_tx_thread_created_ptr", t.at("threads[0]"));
        t.set("_tx_thread_created_count", 4);
        t.set("_tx_timer_system_clock", 1234);
        t.set("_tx_thread_system_state", 0xF0F0F0F0);
        const auto rounds = [&](int n) {
            for (int i = 0; i < n; i++)
                t.round(*rtos);
        };
        rounds(3);
        QVERIFY(!rtos->started() && rtos->tasks().empty());
        t.set("_tx_thread_system_state", 0);
        rounds(20);
        QVERIFY(rtos->started() && rtos->complete() && rtos->doubt().empty() && rtos->hints().empty());
        QCOMPARE(rtos->ticks(), 1234u);
        QCOMPARE(rtos->tasks().size(), size_t(5));
        QCOMPARE(rtos->count(), 5u);
        // Nothing runs: that has a row of its own, as the kernel has no thread for it.
        const auto task = [&](size_t i) { return rtos->tasks()[i]; };
        QVERIFY(task(0).id == 0 && task(0).idle && task(0).state == State::Running && !task(0).stackSize);
        QVERIFY(task(1).name == "one" && task(1).state == State::Ready && task(1).priority == 5 && task(1).basePriority == 9);
        QVERIFY(task(1).stackSize == 256u && task(1).stackUsed == 40u && task(1).stackPeak == 80u);
        QVERIFY(task(2).name == "two" && task(2).state == State::Blocked && task(2).waitingFor == "delay");
        QCOMPARE(task(2).ticksLeft.value_or(0), 4u + 1 + 100 - 32);
        QCOMPARE(task(3).waitingFor, "data in queue orders");
        t.set("threads[1].tx_thread_timer.tx_timer_internal_remaining_ticks", 6);
        rounds(1);
        QCOMPARE(task(2).ticksLeft.value_or(9), 5u);
        t.set("_tx_timer_current_ptr", wheel + 4 * 3); // read a moment later: past it
        rounds(1);
        QCOMPARE(task(2).ticksLeft.value_or(9), 0u);
        t.set("_tx_timer_current_ptr", wheel + 4 * 30);
        QVERIFY(!task(3).ticksLeft);
        QCOMPARE(task(4).waitingFor, "mutex lock, held by one");

        t.set("_tx_thread_current_ptr", t.at("threads[0]"));
        t.set("queue.tx_queue_enqueued", 1);
        t.set("threads[3].tx_thread_state", 3);
        t.memory[t.at("stack[2]") + 100] = 1; // more was used
        rounds(12);
        QVERIFY(task(0).state == State::Ready && task(1).state == State::Running && !task(1).stackUsed);
        QCOMPARE(task(3).waitingFor, "space in queue orders");
        QCOMPARE(task(3).stackPeak.value_or(0), 256u - 100);
        QVERIFY(task(4).state == State::Suspended && task(4).waitingFor.empty());

        // One is deleted, and what takes its place starts with a stack that was not used yet.
        t.set("threads[1].tx_thread_created_next", t.at("threads[3]"));
        t.set("_tx_thread_created_count", 3);
        rounds(2);
        QVERIFY(rtos->complete() && rtos->tasks().size() == 4 && task(3).name == "four");
        t.set("threads[1].tx_thread_created_next", t.at("threads[2]"));
        // It is in the ring, but was read before it was made.
        t.set("threads[2].tx_thread_id", 0);
        rounds(1);
        QVERIFY(rtos->complete() && rtos->tasks().size() == 4);
        t.set("threads[2].tx_thread_id", 0x54485244);
        t.memory[t.at("stack[2]") + 100] = 0xEFEFEFEF;
        rounds(12);
        QVERIFY(rtos->complete() && rtos->tasks().size() == 5);
        QCOMPARE(task(3).stackPeak.value_or(0), 80u);

        // Another program than this one, for more than a moment.
        t.set("threads[0].tx_thread_id", 1);
        rounds(2);
        QVERIFY(rtos->doubt().empty());
        rounds(4);
        QVERIFY(!rtos->doubt().empty() && rtos->tasks().empty() && !rtos->complete());
        t.set("threads[0].tx_thread_id", 0x54485244);
        rounds(20);
        QVERIFY(rtos->doubt().empty() && rtos->complete());
        t.set("_tx_thread_created_count", 50000);
        rounds(4);
        QVERIFY(!rtos->doubt().empty());
    }

    void rtxThreads()
    {
        using State = probe::RtosTask::State;
        const auto p = probe::readProgram(TEST_DATA "/rtx.elf");
        const auto rtos = probe::findRtos(p);
        QVERIFY(rtos != nullptr);
        QCOMPARE(rtos->name(), "RTX5");
        QCOMPARE(probe::rtosInSymbols(TEST_DATA "/rtx.elf"), "RTX5");
        QVERIFY(!rtos->lowIsUrgent() && rtos->current() && rtos->current()->address == p.node("osRtxInfo.thread.run.curr")->address);
        Target t{p, {}};
        const auto call = [&](const std::string &pointer, int slot, const char *name) {
            const uint32_t at = t.at("names[" + std::to_string(slot) + "]");
            uint32_t words[2] = {};
            std::memcpy(words, name, strlen(name));
            t.memory[at] = words[0];
            t.memory[at + 4] = words[1];
            t.set(pointer, at);
        };
        const auto thread = [&](int i, const char *member = "") { return t.at("threads[" + std::to_string(i) + "]" + member); };
        const auto state = [&](int i, uint32_t s) { t.memory[thread(i)] = 0xF1 | s << 8; };
        const char *const names[] = {"idle", "one", "two", "three", "four", "five"};
        for (int i = 0; i < 6; i++) {
            const uint32_t stack = t.at("stack[" + std::to_string(i) + "]");
            call("threads[" + std::to_string(i) + "].name", i, names[i]);
            state(i, 1);
            t.memory[thread(i, ".stack_mem")] = stack;
            t.memory[thread(i, ".stack_size")] = 256;
            t.memory[thread(i, ".sp")] = stack + 256 - 40;
            t.memory[thread(i, ".priority")] = 24 | 24 << 8;
            t.memory[stack] = 0xE25A2EA5;
            for (uint32_t a = 4; a < 256; a += 4)
                t.memory[stack + a] = a < 256 - 80 ? 0xCCCCCCCC : a;
        }
        t.memory[thread(0, ".priority")] = 1 | 1 << 8;
        t.memory[thread(1, ".priority")] = 48 | 8 << 8;
        t.memory[t.at("queue")] = 0xFA;
        t.memory[t.at("mutex")] = 0xF5;
        call("queue.name", 6, "orders");
        call("mutex.name", 7, "lock");
        t.set("mutex.owner_thread", thread(1));
        // The idle one runs, one is ready, two and three sleep, and four and five want the same mutex.
        t.set("osRtxInfo.version", 50090001);
        t.set("osRtxInfo.kernel.tick", 1234);
        t.set("osRtxInfo.thread.run.curr", thread(0));
        t.set("osRtxInfo.thread.idle", thread(0));
        t.set("osRtxInfo.thread.ready.thread_list", thread(1));
        t.set("osRtxInfo.thread.delay_list", thread(2));
        t.set("osRtxInfo.thread.wait_list", thread(4));
        t.memory[thread(2, ".delay_next")] = thread(3);
        t.memory[thread(2, ".delay")] = 10;
        t.memory[thread(3, ".delay")] = 25;
        t.memory[thread(4, ".delay_next")] = thread(5);
        for (const int i : {4, 5})
            t.memory[thread(i, ".delay")] = 0xFFFFFFFF;
        state(0, 2);
        state(2, 0x13);
        state(3, 0x83);
        t.memory[thread(3, ".thread_prev")] = t.at("queue");
        state(4, 0x53);
        t.memory[thread(4, ".thread_prev")] = t.at("mutex");
        state(5, 0x53);
        t.memory[thread(5, ".thread_prev")] = thread(4);
        const auto rounds = [&](int n) {
            for (int i = 0; i < n; i++)
                t.round(*rtos);
        };
        const auto task = [&](const char *name) {
            for (const auto &x : rtos->tasks())
                if (x.name == name)
                    return x;
            return probe::RtosTask{};
        };
        t.memory[t.at("osRtxInfo.kernel.state")] = 1;
        rounds(4);
        QVERIFY(!rtos->started() && rtos->tasks().empty() && rtos->doubt().empty());
        t.memory[t.at("osRtxInfo.kernel.state")] = 2;
        rounds(20);
        QVERIFY(rtos->started() && rtos->complete() && rtos->doubt().empty() && rtos->hints().empty());
        QCOMPARE(rtos->tasks().size(), size_t(6));
        QCOMPARE(rtos->ticks(), 1234u);
        QVERIFY(task("idle").idle && task("idle").state == State::Running && !task("idle").stackUsed);
        QVERIFY(task("one").state == State::Ready && task("one").priority == 48 && task("one").basePriority == 8 && !task("one").idle);
        QVERIFY(task("one").stackSize == 256u && task("one").stackUsed == 40u && task("one").stackPeak == 80u);
        QVERIFY(task("two").waitingFor == "delay" && task("two").ticksLeft == 10u);
        QCOMPARE(task("three").waitingFor, "data in queue orders");
        QCOMPARE(task("three").ticksLeft.value_or(0), 35u); // counted from the one before
        QCOMPARE(task("four").waitingFor, "mutex lock, held by one");
        QCOMPARE(task("five").waitingFor, "mutex lock, held by one");
        QVERIFY(!task("five").ticksLeft && task("five").state == State::Blocked);
        // The list is being changed, so nothing leads to the third one. It still wakes at the same time.
        t.memory[thread(2, ".delay_next")] = 0;
        t.memory[thread(3, ".delay_prev")] = thread(1);
        t.set("osRtxInfo.kernel.tick", 1240);
        rounds(1);
        QCOMPARE(task("three").ticksLeft.value_or(0), 29u);
        t.memory[thread(2, ".delay_next")] = thread(3);
        t.set("osRtxInfo.kernel.tick", 1234);
        QCOMPARE(task("two").saved.returnByte, thread(2, ".priority") + 2);

        // The first in the list ended while it was read, and what it led to is gone. The next still names it.
        t.memory[thread(2)] = 0;
        t.memory[thread(2, ".delay_next")] = 0x2000F000;
        t.memory[thread(3, ".delay_prev")] = thread(2);
        t.memory[thread(3, ".delay")] = 60;
        rounds(1);
        QCOMPARE(task("three").ticksLeft.value_or(0), 60u);
        state(2, 0x13);
        t.memory[thread(2, ".delay_next")] = thread(3);
        rounds(3);

        // One waits for another to end, one is suspended, one for flags. One is just between two lists.
        state(4, 0x23);
        t.memory[thread(2, ".thread_join")] = thread(4);
        t.memory[thread(4, ".thread_prev")] = 0;
        state(5, 0x03);
        t.memory[thread(5, ".thread_prev")] = 0;
        state(3, 0x33);
        t.memory[thread(3, ".wait_flags")] = 6;
        t.set("osRtxInfo.thread.ready.thread_list", 0);
        rounds(3);
        QCOMPARE(task("four").waitingFor, "the end of two");
        QVERIFY(task("five").state == State::Suspended && task("five").waitingFor.empty());
        QCOMPARE(task("three").waitingFor, "thread flags (0x6)");
        QVERIFY(rtos->complete() && task("one").state == State::Ready);
        // And one has ended.
        t.memory[thread(1)] = 0;
        rounds(1);
        QVERIFY(rtos->complete() && rtos->tasks().size() == 5 && task("one").name.empty());

        // Another program than this one, for more than a moment.
        t.set("osRtxInfo.version", 7);
        rounds(2);
        QVERIFY(rtos->doubt().empty());
        rounds(4);
        QVERIFY(!rtos->doubt().empty() && rtos->tasks().empty() && !rtos->complete());
        t.set("osRtxInfo.version", 50090001);
        rounds(20);
        QVERIFY(rtos->doubt().empty() && rtos->complete());
    }

    void zephyrThreads_data()
    {
        QTest::addColumn<bool>("minimal");
        QTest::newRow("with a list of threads") << false;
        QTest::newRow("without") << true;
    }
    void zephyrThreads()
    {
        using State = probe::RtosTask::State;
        QFETCH(bool, minimal);
        const std::string path = std::string(TEST_DATA) + (minimal ? "/zephyr-minimal.elf" : "/zephyr.elf");
        const auto p = probe::readProgram(path);
        const auto rtos = probe::findRtos(p);
        QVERIFY(rtos != nullptr);
        QCOMPARE(rtos->name(), "Zephyr");
        QCOMPARE(probe::rtosInSymbols(path), "Zephyr");
        QVERIFY(rtos->lowIsUrgent() && rtos->current() && rtos->current()->address == p.node("_kernel.cpus[0].current")->address);
        Target t{p, {}};
        const std::string threads[] = {"z_idle_threads[0]", "z_main_thread", "_k_thread_obj_reader", "_k_thread_obj_writer", "workers[0]", "workers[1]"};
        const char *const names[] = {"idle", "main", "rd", "wr", "w0", "w1"};
        const int8_t priorities[] = {15, 0, 5, -2, 7, 7};
        const auto state = [&](int i, uint32_t s) { t.memory[t.at(threads[i] + ".base.prio")] = uint8_t(priorities[i]) | s << 16; };
        for (int i = 0; i < 6; i++) {
            const uint32_t stack = t.at("stack[" + std::to_string(i) + "]");
            state(i, 0x80);
            t.set(threads[i] + ".stack_info.start", stack);
            t.set(threads[i] + ".stack_info.size", 256);
            t.set(threads[i] + ".callee_saved.psp", stack + 256 - 40);
            for (uint32_t a = 0; a < 256; a += 4)
                t.memory[stack + a] = a < 256 - 80 ? 0xAAAAAAAA : a;
            if (!minimal) {
                uint32_t name = 0;
                std::memcpy(&name, names[i], strlen(names[i]));
                t.memory[t.at(threads[i] + ".name")] = name;
                if (i < 5)
                    t.set(threads[i] + ".next_thread", t.at(threads[i + 1]));
            }
        }
        if (!minimal)
            t.set("_kernel.threads", t.at(threads[0]));
        // main sleeps, the reader wants an order, the writer the mutex that one of the workers has.
        const auto timeout = [&](int i) { return t.at(threads[i] + ".base.timeout"); };
        const uint32_t list = t.at("timeout_list"), timer = t.at("a_timer[0]");
        const auto link = [&](std::vector<uint32_t> ring) {
            for (size_t i = 0; i < ring.size(); i++) {
                t.memory[ring[i]] = ring[(i + 1) % ring.size()];
                t.memory[ring[(i + 1) % ring.size()] + 4] = ring[i];
            }
        };
        link({list, timeout(1), timer, timeout(2)});
        t.memory[timeout(1) + 8] = 10;
        t.memory[timer + 8] = 5; // not a thread's
        t.memory[timeout(2) + 8] = 20;
        state(1, 4);
        state(2, 2);
        t.set(threads[2] + ".base.pended_on", t.at("orders"));
        t.set("orders.max_msgs", 4);
        state(3, 2);
        t.set(threads[3] + ".base.pended_on", t.at("lock"));
        t.set("lock.owner", t.at(threads[4]));
        t.memory[t.at("workers[0].base.prio")] = 0xFE | 0x80 << 16; // raised
        t.set("workers[0].held_mutexes.head", 0x20000010);
        t.memory[t.at("workers[0].orig_prio")] = 7;
        state(5, 2);
        t.set("workers[1].base.pended_on", t.at("device.ready[1]"));
        t.memory[t.at("curr_tick")] = 1000;
        const auto rounds = [&](int n) {
            for (int i = 0; i < n; i++)
                t.round(*rtos);
        };
        const auto task = [&](int i) {
            for (const auto &x : rtos->tasks())
                if (x.id == t.at(threads[i]))
                    return x;
            return probe::RtosTask{};
        };
        rounds(3);
        QVERIFY(!rtos->started() && rtos->tasks().empty() && rtos->doubt().empty());
        t.set("_kernel.cpus[0].idle_thread", t.at(threads[0]));
        t.set("_kernel.cpus[0].current", t.at(threads[0]));
        rounds(20);
        QVERIFY(rtos->started() && rtos->complete() && rtos->doubt().empty());
        QCOMPARE(rtos->tasks().size(), size_t(6));
        QCOMPARE(rtos->ticks(), 1000u);
        QCOMPARE(rtos->hints().size(), size_t(minimal ? 2 : 0));
        const char *const variables[] = {"idle", "main", "reader", "writer", "workers[0]", "workers[1]"};
        for (int i = 0; i < 6; i++)
            QCOMPARE(task(i).name, minimal ? variables[i] : names[i]);
        QVERIFY(task(0).idle && task(0).state == State::Running && !task(0).stackUsed && !task(1).idle);
        QVERIFY(task(1).state == State::Blocked && task(1).waitingFor == "delay" && task(1).ticksLeft == 10u);
        QCOMPARE(task(2).waitingFor, "data in queue orders");
        QCOMPARE(task(2).ticksLeft.value_or(0), 35u);
        QCOMPARE(task(3).waitingFor, std::string("mutex lock, held by ") + (minimal ? "workers[0]" : "w0"));
        QVERIFY(task(3).priority == -2 && task(3).basePriority == -2 && !task(3).ticksLeft);
        QVERIFY(task(4).state == State::Ready && task(4).priority == -2 && task(4).basePriority == 7);
        QCOMPARE(task(5).waitingFor, "semaphore device.ready[1]");
        QVERIFY(task(1).stackSize == 256u && task(1).stackUsed == 40u && task(1).stackPeak == 80u);
        QVERIFY(task(1).saved.pointer == t.at("z_main_thread.callee_saved.psp") && task(1).saved.low == t.at("z_main_thread.callee_saved.v1"));
        QVERIFY(task(1).saved.returnByte == t.at("z_main_thread.arch.mode_exc_return") && task(1).saved.high == t.at("z_main_thread.arch.preempt_float"));

        // A number that is far off has to be seen twice.
        t.memory[timer + 8] = 5000;
        rounds(1);
        QCOMPARE(task(2).ticksLeft.value_or(0), 35u);
        rounds(1);
        QCOMPARE(task(2).ticksLeft.value_or(0), 5030u);
        t.memory[timer + 8] = 5;
        rounds(2);
        QCOMPARE(task(2).ticksLeft.value_or(0), 35u);

        // The timer was taken out of the list between two of the reads.
        t.memory[timer] = t.memory[timer + 4] = 0;
        t.memory[timeout(2) + 4] = timeout(1);
        t.memory[timeout(2) + 8] = 25;
        rounds(1);
        QCOMPARE(task(2).ticksLeft.value_or(0), 35u);
        link({list, timeout(1), timeout(2)});
        t.memory[t.at("curr_tick")] = 1010; // the first one wakes, and is suspended
        t.set("orders.used_msgs", 4);
        state(1, 0x10);
        t.memory[timeout(1)] = t.memory[timeout(1) + 4] = 0;
        link({list, timeout(2)});
        t.set("workers[1].base.pended_on", t.at("z_main_thread.join_queue"));
        rounds(3);
        QCOMPARE(task(2).waitingFor, "space in queue orders");
        QCOMPARE(task(2).ticksLeft.value_or(0), 25u);
        QVERIFY(task(1).state == State::Suspended && task(1).waitingFor.empty() && !task(1).ticksLeft);
        QCOMPARE(task(5).waitingFor, "the end of main");
        // One ends. The list forgets it.
        state(1, 8);
        if (!minimal)
            t.set(threads[0] + ".next_thread", t.at(threads[2]));
        rounds(2);
        QVERIFY(rtos->complete() && rtos->tasks().size() == (minimal ? 6 : 5) && (!minimal || task(1).state == State::Deleted));

        // Another program than this one, for more than a moment.
        t.set("_kernel.cpus[0].idle_thread", t.at(threads[1]));
        rounds(2);
        QVERIFY(rtos->doubt().empty());
        rounds(4);
        QVERIFY(!rtos->doubt().empty() && rtos->tasks().empty() && !rtos->complete());
        t.set("_kernel.cpus[0].idle_thread", t.at(threads[0]));
        rounds(20);
        QVERIFY(rtos->doubt().empty() && rtos->complete());
    }

    // What a kernel built with configUSE_TRACE_FACILITY and run-time counters tells as well.
    void tracedTasks()
    {
        const auto p = probe::readProgram(TEST_DATA "/kernel.elf");
        const auto rtos = probe::findRtos(p);
        Target t{p, {}};
        for (int i = 0; i < 2; i++) {
            const std::string tcb = "tcb[" + std::to_string(i) + "]";
            const uint32_t stack = t.at("stack[" + std::to_string(i) + "]");
            t.set(tcb + ".pxStack", stack);
            t.set(tcb + ".pxTopOfStack", stack + 200);
            for (uint32_t a = 0; a < 256; a += 4)
                t.memory[stack + a] = a < 100 ? 0xA5A5A5A5 : a;
            for (const char *item : {".xStateListItem", ".xEventListItem"})
                t.memory[t.at(tcb + item) + 12] = t.at(tcb);
            t.memory[t.at(tcb + ".pcTaskName")] = 'a' + uint32_t(i);
            t.set(tcb + ".uxTCBNumber", uint32_t(i) + 1);
            t.set(tcb + ".ulRunTimeCounter", 0xFFFFFFF0);
        }
        for (const char *list : {"pxReadyTasksLists[1]", "pxReadyTasksLists[2]", "xDelayedTaskList1", "xDelayedTaskList2"})
            t.list(list, {});
        t.list("pxReadyTasksLists[0]", {0});
        t.list("xSuspendedTaskList", {1});
        t.set("pxDelayedTaskList", t.at("xDelayedTaskList1"));
        t.set("pxCurrentTCB", t.at("tcb[0]"));
        t.set("uxCurrentNumberOfTasks", 2);
        t.set("xTickCount", 100);
        t.set("xSchedulerRunning", 1);
        // The second one waits for a semaphore.
        t.list("queue.xTasksWaitingToSend", {});
        t.list("queue.xTasksWaitingToReceive", {1}, "xEventListItem");
        for (const char *list : {"queue.xTasksWaitingToSend", "queue.xTasksWaitingToReceive"})
            t.set(std::string(list) + ".xListEnd.xItemValue", 0xFFFFFFFF);
        t.set("queue.uxLength", 1);
        t.set("handle", t.at("queue"));
        const auto waiting = [&](uint32_t type, uint32_t head, uint32_t size) {
            rtos->clear();
            t.memory[t.at("queue.ucQueueType")] = type;
            t.set("queue.pcHead", head);
            t.set("queue.uxItemSize", size);
            for (int i = 0; i < 8; i++)
                t.round(*rtos);
            return rtos->tasks().size() == 2 ? rtos->tasks()[1].waitingFor : std::string("?");
        };
        QCOMPARE(waiting(3, 0x20000000, 0), "binary semaphore handle");
        QCOMPARE(waiting(2, 0x20000000, 0), "counting semaphore handle");
        QCOMPARE(waiting(1, 0, 0), "mutex handle");
        QCOMPARE(waiting(4, 0, 0), "recursive mutex handle");
        QCOMPARE(waiting(5, 0x20000000, 4), "queue set handle");
        QCOMPARE(waiting(0, 0x20000000, 4), "data in queue handle");
        QVERIFY(waiting(77, 0x20000000, 0).ends_with("semaphore handle"));
        t.set("handle", 0);
        t.set("queue.uxQueueNumber", 12);
        QVERIFY(waiting(3, 0x20000000, 0).ends_with(" (number 12)"));
        QVERIFY(rtos->tasks()[0].number == 1u && rtos->tasks()[1].number == 2u);

        // The load by the counters, which wrap here.
        CountedLoad counted;
        QVERIFY(!counted.update(*rtos, 0));
        const auto after = [&](uint32_t first, uint32_t second, double now) {
            t.memory[t.at("tcb[0].ulRunTimeCounter")] += first;
            t.memory[t.at("tcb[1].ulRunTimeCounter")] += second;
            t.memory[t.at("xTickCount")] += 10;
            t.round(*rtos);
            return counted.update(*rtos, now);
        };
        QVERIFY(!after(0, 0, 0.5)); // too soon
        QVERIFY(after(75, 25, 1));
        QCOMPARE(counted.load().at(t.at("tcb[0]")), 0.75);
        QCOMPARE(counted.load().at(t.at("tcb[1]")), 0.25);
        QVERIFY(after(0, 0, 2)); // no other task had the core
        QVERIFY(counted.load() == (std::map<uint32_t, double>{{t.at("tcb[0]"), 1.0}}));
        QVERIFY(!counted.update(*rtos, 9)); // halted: the ticks stand still

        // While a new task is still to be found, the last result stands, and the next one covers the whole time.
        t.memory[t.at("uxCurrentNumberOfTasks")]++;
        QVERIFY(!after(30, 10, 9.3) && !rtos->complete());
        QCOMPARE(counted.load().at(t.at("tcb[0]")), 1.0);
        t.memory[t.at("uxCurrentNumberOfTasks")]--;
        QVERIFY(after(30, 10, 9.6));
        QCOMPARE(counted.load().at(t.at("tcb[0]")), 0.75);

        // Another task takes the place of the second one. Nothing of that may stick.
        const uint32_t peak = rtos->tasks()[1].stackPeak.value_or(0);
        for (uint32_t a = 0; a < 240; a += 4)
            t.memory[t.at("stack[1]") + a] = 0xA5A5A5A5;
        t.set("tcb[1].pxTopOfStack", t.at("stack[1]") + 240);
        t.set("tcb[1].uxTCBNumber", 3);
        t.set("tcb[1].ulRunTimeCounter", 50);
        for (int i = 0; i < 8; i++)
            t.round(*rtos);
        QVERIFY(peak == 156 && rtos->tasks()[1].stackPeak == 16u && rtos->tasks()[1].number == 3u);
        QVERIFY(after(150, 0, 11));
        QCOMPARE(counted.load().at(t.at("tcb[1]")), 0.25);
    }

    // With configUSE_16_BIT_TICKS, where the count wraps about once a minute.
    void shortTicks()
    {
        const auto p = probe::readProgram(TEST_DATA "/kernel16.elf");
        const auto rtos = probe::findRtos(p);
        QVERIFY(rtos != nullptr);
        Target t{p, {}};
        const auto half = [&](uint32_t a, uint32_t v) { // the other half is something else
            auto &w = t.memory.try_emplace(a & ~3u, 0xABCDABCD).first->second;
            w = a & 2 ? (w & 0xFFFF) | v << 16 : (w & 0xFFFF0000) | v;
        };
        for (int i = 0; i < 3; i++) {
            const std::string tcb = "tcb[" + std::to_string(i) + "]";
            const uint32_t stack = t.at("stack[" + std::to_string(i) + "]");
            t.set(tcb + ".pxStack", stack);
            t.set(tcb + ".pxTopOfStack", stack + 200);
            for (const char *item : {".xStateListItem", ".xEventListItem"})
                t.memory[t.at(tcb + item) + 12] = t.at(tcb);
            t.memory[t.at(tcb + ".pcTaskName")] = 'a' + uint32_t(i);
            t.set(tcb + ".uxTCBNumber", uint32_t(i) + 1);
        }
        for (const char *list : {"pxReadyTasksLists[1]", "pxReadyTasksLists[2]", "xDelayedTaskList2"})
            t.list(list, {});
        t.list("pxReadyTasksLists[0]", {0});
        t.list("xDelayedTaskList1", {1});
        t.list("xSuspendedTaskList", {2});
        t.set("pxDelayedTaskList", t.at("xDelayedTaskList1"));
        t.set("pxCurrentTCB", t.at("tcb[0]"));
        t.set("uxCurrentNumberOfTasks", 3);
        t.set("xSchedulerRunning", 1);
        half(t.at("xTickCount"), 0xFFF0);
        half(t.at("tcb[1].xStateListItem.xItemValue"), 0xFFF8);
        // The third one waits for a queue. The ends of its lists have the longest time there is.
        t.list("queue.xTasksWaitingToSend", {});
        t.list("queue.xTasksWaitingToReceive", {2}, "xEventListItem");
        for (const char *list : {"queue.xTasksWaitingToSend", "queue.xTasksWaitingToReceive"})
            half(t.at(std::string(list) + ".xListEnd.xItemValue"), 0xFFFF);
        t.set("queue.uxLength", 1);
        t.set("queue.uxItemSize", 4);
        t.set("queue.pcHead", 0x20000000);
        t.set("handle", t.at("queue"));
        for (int i = 0; i < 8; i++)
            t.round(*rtos);
        QVERIFY(rtos->complete() && rtos->tasks().size() == 3 && rtos->doubt().empty());
        QCOMPARE(rtos->ticks(), 0xFFF0u);
        QCOMPARE(rtos->tasks()[1].ticksLeft.value_or(0), 8u);
        QCOMPARE(rtos->tasks()[2].waitingFor, "data in queue handle");
        // It wraps. The tasks stay.
        half(t.at("xTickCount"), 3);
        t.list("xDelayedTaskList1", {});
        t.list("xDelayedTaskList2", {1});
        t.set("pxDelayedTaskList", t.at("xDelayedTaskList2"));
        half(t.at("tcb[1].xStateListItem.xItemValue"), 10);
        t.round(*rtos);
        QVERIFY(rtos->tasks().size() == 3 && rtos->tasks()[1].ticksLeft == 7u);
        // A reset, on the other hand.
        half(t.at("xTickCount"), 0x5000);
        t.round(*rtos);
        half(t.at("xTickCount"), 1);
        t.round(*rtos);
        QVERIFY(!rtos->complete());
    }

    // What another program has where the kernel's variables would be.
    void kernelInDoubt()
    {
        const auto p = probe::readProgram(TEST_DATA "/kernel.elf");
        const auto rtos = probe::findRtos(p);
        Target t{p, {}};
        const auto rounds = [&](int n) {
            for (int i = 0; i < n; i++)
                t.round(*rtos);
            return rtos->doubt();
        };
        t.set("xSchedulerRunning", 1);
        t.set("uxCurrentNumberOfTasks", 2264014706);
        t.set("xTickCount", 2263966727);
        QCOMPARE(rounds(2), ""); // one odd moment is no reason
        QCOMPARE(rounds(1), "it counts 2264014706 tasks");
        for (uint32_t i = 1; i < 6; i++) { // it changes all the time, and looks like resets
            t.set("xTickCount", 2000000000 / (i * i));
            QCOMPARE(rounds(1), "it counts 2264014706 tasks");
        }
        t.set("xSchedulerRunning", 0x20001234);
        QCOMPARE(rounds(3), "xSchedulerRunning is 536875572, and not 0 or 1");
        QVERIFY(rtos->tasks().empty() && !rtos->complete());
        // A likely number, but no tasks.
        t.set("xSchedulerRunning", 1);
        t.set("uxCurrentNumberOfTasks", 5);
        QCOMPARE(rounds(5), "");
        QCOMPARE(rounds(10), "it counts 5 tasks, but nothing leads to one");
        // Then the right program runs.
        t.set("xSchedulerRunning", 0);
        QCOMPARE(rounds(1), "");
        QVERIFY(!rtos->started());
    }

    // Bad pointers must not lead it astray, or to addresses outside memory.
    void damagedTasks()
    {
        const auto p = probe::readProgram(TEST_DATA "/kernel.elf");
        const auto rtos = probe::findRtos(p);
        QVERIFY(rtos != nullptr);
        std::mt19937 random(1);
        for (int run = 0; run < 300; run++) {
            Target t{p, {}};
            const uint32_t bases[] = {t.at("tcb"), t.at("stack"), t.at("pxReadyTasksLists"), 0, 0xE000E000, 0x40000000, 0xFFFFFFF0, 0x20000000};
            for (const char *root : {"tcb", "pxReadyTasksLists", "xDelayedTaskList1", "xDelayedTaskList2", "xSuspendedTaskList"})
                for (uint32_t i = 0; i < p.types[size_t(p.node(root)->type)].size; i += 4)
                    t.memory[t.at(root) + i] = bases[random() % 8] + 4 * (random() % 90);
            for (int i = 0; i < 4; i++) // some of them are nearly right
                for (const char *item : {".xStateListItem", ".xEventListItem"}) {
                    const std::string tcb = "tcb[" + std::to_string(i) + "]";
                    t.set(tcb + item + ".pvOwner", t.at(tcb));
                    t.set(tcb + ".uxPriority", random() % 4);
                    if (random() % 2)
                        t.set(tcb + ".xStateListItem.pxContainer", t.at("xDelayedTaskList1"));
                }
            t.set("pxCurrentTCB", t.at("tcb[" + std::to_string(random() % 4) + "]"));
            t.set("xSchedulerRunning", 1);
            t.set("uxCurrentNumberOfTasks", 4);
            t.set("xTickCount", random());
            for (int i = 0; i < 10; i++) {
                std::vector<uint32_t> words;
                rtos->addWords(words);
                QVERIFY(words.size() < 20000);
                for (const uint32_t w : words)
                    QVERIFY(w % 4 == 0 && w >= 0x100 && w < 0xA0001000 && !(w >= 0x40001000 && w < 0x5FFFF000));
                t.round(*rtos);
            }
        }
    }

    void watching()
    {
        // Reads that include 0x108 fail.
        probe::Watcher w;
        w.request({0x10C, 0x100, 0x104, 0x108, 0x100, 0x200});
        w.request({0x300}); // busy, so this does nothing
        int asked = 0;
        for (;;) {
            const auto words = w.next(3);
            if (words.empty())
                break;
            QVERIFY(++asked < 10);
            if (asked == 1) {
                w.dropped(); // asks again
            } else if (std::find(words.begin(), words.end(), 0x108u) != words.end()) {
                w.failed();
            } else {
                w.done(words); // each word holds its own address
            }
        }
        const auto s = w.take();
        QVERIFY(s && !w.busy() && !w.take());
        using Result = probe::Snapshot::Result;
        uint32_t v[2] = {};
        auto *out = reinterpret_cast<uint8_t *>(v);
        QVERIFY(s->read(0x100, 8, out) == Result::Ok && v[0] == 0x100 && v[1] == 0x104);
        QVERIFY(s->read(0x10C, 4, out) == Result::Ok && v[0] == 0x10C);
        QVERIFY(s->read(0x10A, 1, out) == Result::Failed && s->read(0x104, 8, out) == Result::Failed);
        QVERIFY(s->read(0x10C, 8, out) == Result::Missing && s->read(0x204, 4, out) == Result::Missing);
        // A late reply to a round that was given up must not count for the next.
        w.request({0x100});
        QCOMPARE(w.next(4).size(), size_t(1));
        w.clear();
        w.request({0x200, 0x300, 0x400, 0x500});
        QCOMPARE(w.next(1), std::vector<uint32_t>{0x200});
        QCOMPARE(w.next(1), std::vector<uint32_t>{0x300}); // before the first has arrived
        w.done(std::vector<uint32_t>{1});
        w.done(std::vector<uint32_t>{2});
        w.failed(); // 0x300, so nothing after it was read either
        QCOMPARE(w.next(4), (std::vector<uint32_t>{0x400, 0x500}));
        w.done(std::vector<uint32_t>{4, 5});
        const auto late = w.take();
        QVERIFY(late && late->read(0x200, 4, out) == Result::Ok && v[0] == 2);
        QVERIFY(late->read(0x300, 4, out) == Result::Failed && late->read(0x400, 4, out) == Result::Ok && v[0] == 4);
    }

    void refreshing()
    {
        using probe::Refresher;
        uint32_t value = 0;
        // Answers whatever is asked. Returns how many rounds of three words that made.
        const auto run = [&](probe::Memory::Errands &e, int ms, uint32_t bad = 0) {
            size_t words = 0;
            QElapsedTimer t;
            t.start();
            while (t.elapsed() < ms) {
                const auto next = e.next(16);
                if (next.empty())
                    continue;
                if (std::find(next.begin(), next.end(), bad) != next.end()) {
                    e.failed();
                    continue;
                }
                e.done(std::vector<uint32_t>(next.size(), value++));
                words += next.size();
            }
            return words / 3;
        };
        Refresher r;
        QCOMPARE(run(r, 20), size_t(0));
        QVERIFY(r.wait() > 1);
        r.set({0x108, 0x100, 0x104}, Refresher::kOnce);
        QCOMPARE(r.wait(), 0.0);
        QCOMPARE(run(r, 20), size_t(1));
        r.set({0x100, 0x104, 0x108}, Refresher::kOnce); // the same again
        QCOMPARE(run(r, 20), size_t(0));
        auto u = r.take();
        QVERIFY(u && u->rounds == 1 && u->bytes == 12 && u->changed.empty() && !r.take());
        r.again();
        QCOMPARE(run(r, 20), size_t(1));
        u = r.take();
        QVERIFY(u && u->changed.size() == 3);
        r.set({0x100, 0x104, 0x108}, 100);
        const auto n = run(r, 300);
        QVERIFY(n >= 20 && n <= 31);
        u = r.take();
        QVERIFY(u && u->rounds >= n - 1 && u->changed.size() == 3);
        r.set({0x100, 0x104, 0x108}, Refresher::kMost);
        QVERIFY(run(r, 100) > 500);
        r.set({}, 100);
        run(r, 5);
        QCOMPARE(run(r, 20), size_t(0));

        // Taking turns. One that fails does not spoil the others.
        Refresher a, b;
        probe::Watcher first;
        probe::ErrandQueue all({&first, &a, &b});
        a.set({0x200}, Refresher::kOnce);
        b.set({0x300}, Refresher::kOnce);
        first.request({0x100});
        QCOMPARE(all.next(8), std::vector<uint32_t>{0x100});
        const auto second = all.next(8), third = all.next(8);
        QVERIFY(second.size() == 1 && third.size() == 1 && second != third && all.next(8).empty());
        all.done(std::vector<uint32_t>{1});
        all.failed();
        QCOMPARE(all.next(8), third); // was lost with it
        all.done(std::vector<uint32_t>{3});
        QVERIFY(first.take() && all.next(8).empty());
        uint8_t bytes[4];
        const auto ua = a.take(), ub = b.take();
        QVERIFY(ua && ub);
        using Result = probe::Snapshot::Result;
        QVERIFY(ua->latest.read(0x200, 4, bytes) == (second[0] == 0x200 ? Result::Failed : Result::Ok));
        QVERIFY(ub->latest.read(0x300, 4, bytes) == (second[0] == 0x200 ? Result::Ok : Result::Failed));
        a.set({0x200, 0x204}, Refresher::kMost);
        b.set({0x300, 0x304}, Refresher::kMost);
        run(all, 50);
        QVERIFY(std::abs(double(a.take()->rounds) / double(b.take()->rounds) - 1) < 0.2);
    }

    // Records f(t) with the timing the MCU-Link really has: 28 samples 83 us apart, then
    // one gap that is 14 us longer.
    static double record(History &h, const Variable &v, int count, double t, const std::function<double(double)> &f)
    {
        for (int i = 0; i < count; i++) {
            h.append({v}, std::vector<double>{t, f(t)});
            t += i % 28 == 27 ? 97e-6 : 83e-6;
        }
        return t;
    }

    void spectrumOfTones_data()
    {
        QTest::addColumn<double>("hz");
        QTest::addColumn<double>("tolerance"); // of the amplitude
        QTest::newRow("low") << 50.3 << 0.001;
        QTest::newRow("sixteenth") << 744.0 << 0.002;
        QTest::newRow("tenth") << 1191.0 << 0.01;
        QTest::newRow("quarter") << 2977.0 << 0.12;
    }

    void spectrumOfTones()
    {
        QFETCH(double, hz);
        QFETCH(double, tolerance);
        History h(16384);
        const Variable v{"v", 0, Type::F32};
        h.setVariables({v});
        record(h, v, 9000, 5, [&](double t) { return 100 + 3 * std::sin(2 * std::numbers::pi * hz * t + 1); });
        const auto s = computeSpectrum(h, 0, h.end(), 8192);
        QVERIFY(s);
        QCOMPARE(s->amplitude.size(), size_t(4096));
        qInfo("%g Hz: found %.4f Hz, amplitude %.4f of 3", hz, s->peakHz, s->peakAmplitude);
        QVERIFY(std::abs(s->peakHz - hz) < s->binHz * 0.05);
        QVERIFY(std::abs(s->peakAmplitude / 3 - 1) < tolerance);
        QVERIFY(std::abs(s->mean - 100) < 0.1);
    }

    void spectrumStopsAtGaps()
    {
        History h(16384);
        const Variable v{"v", 0, Type::F32};
        h.setVariables({v});
        const auto f = [](double t) { return std::sin(2 * std::numbers::pi * 200 * t); };
        const double t = record(h, v, 5000, 0, f);
        QCOMPARE(computeSpectrum(h, 0, h.end(), 4096)->amplitude.size(), size_t(2048));
        record(h, v, 200, t + 0.01, f);
        QVERIFY(!computeSpectrum(h, 0, h.end(), 4096)); // too short after the gap
        record(h, v, 1000, h.time(h.end() - 1) + 83e-6, f);
        QCOMPARE(computeSpectrum(h, 0, h.end(), 4096)->amplitude.size(), size_t(512));
        QCOMPARE(computeSpectrum(h, 0, 5000, 4096)->amplitude.size(), size_t(2048)); // looking back
        h.append({}, std::vector<double>{h.time(h.end() - 1) + 83e-6});              // no value
        QVERIFY(!computeSpectrum(h, 0, h.end(), 4096));
        QVERIFY(!computeSpectrum(History(8), 0, 0, 1024));
    }

    // As polled at 30,000 per second with SWO on: every 5 ms or so it takes 250 us to read that.
    void spectrumAcrossBreaks()
    {
        History h(16384), frames(16384);
        const Variable v{"v", 0, Type::F32};
        h.setVariables({v});
        frames.setVariables({v});
        frames.setFrames(true);
        double t = 0;
        for (int i = 0; i < 9000; i++) {
            t += i % 145 == 144 ? 250e-6 : 33e-6;
            const std::vector<double> row{t, 2 * std::sin(2 * std::numbers::pi * 200 * t)};
            h.append({v}, row);
            frames.append({v}, row);
        }
        for (const size_t points : {1024, 8192}) {
            const auto s = computeSpectrum(h, 0, h.end(), points);
            QVERIFY(s && s->amplitude.size() == points / 2);
            qInfo("found %.3f Hz, amplitude %.4f of 2", s->peakHz, s->peakAmplitude);
            QVERIFY(std::abs(s->peakHz - 200) < s->binHz * 0.1 && std::abs(s->peakAmplitude / 2 - 1) < 0.02);
        }
        const auto s = computeSpectrum(frames, 0, frames.end(), 8192); // here some were lost
        QVERIFY(!s || s->amplitude.size() < 256);
    }

    void spectrumOfConstant()
    {
        History h(1024);
        const Variable v{"v", 0, Type::F32};
        h.setVariables({v});
        record(h, v, 600, 0, [](double) { return 7.0; });
        const auto s = computeSpectrum(h, 0, h.end(), 1024);
        QVERIFY(s && std::isfinite(s->peakHz) && s->peakAmplitude < 1e-9);
    }

    void streamFormats()
    {
        QCOMPARE(*probe::parseFormat("i2u4f4"), (std::vector<Type>{Type::I16, Type::U32, Type::F32}));
        QCOMPARE(probe::parseFormat("JScope_t4b1")->size(), size_t(2));
        QCOMPARE(probe::parseFormat("J-Scope_i1u1u2i4")->size(), size_t(4));
        for (const char *bad : {"", "Terminal", "i3", "i", "i2 i2", "JScope_", "i1i1i1i1i1i1i1i1i1"})
            QVERIFY2(!probe::parseFormat(bad), bad);
    }

    // Blocks of 24 frames, noticed up to 300 us late, from a firmware clock 0.25% slow.
    void frameClock()
    {
        const double rate = 47880;
        probe::FrameClock clock;
        double previous = 0, worst = 0;
        uint64_t next = 0;
        uint32_t noise = 1;
        for (uint64_t n = 24; n < 48000 * 10; n += 24) {
            noise = noise * 1664525 + 1013904223;
            clock.observe(7 + double(n) / rate + (noise >> 16) % 300 * 1e-6, n, next);
            for (; clock.ready() && next < n; next++) {
                const double t = clock.time(next);
                QVERIFY(t > previous);
                previous = t;
                if (n > 48000 * 5)
                    worst = std::max(worst, std::abs(t - 7 - double(next) / rate));
            }
            next = n;
        }
        qInfo("rate %.2f of %.0f, worst timing error %.0f us", clock.rate(), rate, worst * 1e6);
        QVERIFY(std::abs(clock.rate() / rate - 1) < 2e-4);
        QVERIFY(worst < 50e-6);
        QCOMPARE(clock.takeJump(), 0.0);
        // 100 ms go missing.
        for (uint64_t n = 48000 * 10; n < 48000 * 11; n += 24)
            clock.observe(7.1 + double(n) / rate, n, n);
        QVERIFY(std::abs(clock.takeJump() / (0.1 * rate) - 1) < 0.01);
    }

    void csv()
    {
        History h(8);
        const Variable f{"f", 0, Type::F32}, i{"m<1,\"x\">", 4, Type::I32}, u{"u", 8, Type::U32};
        h.setVariables({f, i, u});
        h.append({f, i}, std::vector<double>{0.5, double(0.1f), -2147483648.0});
        h.append({f, u}, std::vector<double>{1.0000000014, 1e-20, 4294967295.0});
        h.append({f, i, u}, std::vector<double>{2, INFINITY, 0, 1});
        QBuffer out;
        out.open(QIODevice::WriteOnly);
        QVERIFY(writeCsv(h, 0, 99, out));
        QCOMPARE(out.data(), QByteArray("time_s,f,\"m<1,\"\"x\"\">\",u\n"
                                        "0.500000000,0.1,-2147483648,\n"
                                        "1.000000001,1e-20,,4294967295\n"
                                        "2.000000000,inf,0,1\n"));
        QBuffer closed; // not open, so writing fails
        QTest::ignoreMessage(QtWarningMsg, "QIODevice::write (QBuffer): device not open");
        QVERIFY(!writeCsv(h, 0, 99, closed));
    }

    void machineInterface()
    {
        auto r = parseMi("12^done,bkpt={number=\"1\",line=\"81\",locations=[{n=\"1.1\"},{n=\"1.2\"}]},empty={},none=[]");
        QVERIFY(r.kind == MiRecord::Kind::Result && r.token == 12 && r.name == "done");
        const auto bkpt = r.data["bkpt"].toMap();
        QCOMPARE(bkpt["line"].toString(), "81");
        QCOMPARE(bkpt["locations"].toList()[1].toMap()["n"].toString(), "1.2");
        QVERIFY(r.data.contains("empty") && r.data["none"].toList().isEmpty());
        r = parseMi("*stopped,stack=[frame={level=\"0\"},frame={level=\"1\"}],text=\"a \\\"b\\\"\\n\\303\\251 \\\\\"");
        QVERIFY(r.kind == MiRecord::Kind::Exec && r.token == -1);
        QCOMPARE(r.data["stack"].toList()[1].toMap()["level"].toString(), "1");
        QCOMPARE(r.data["text"].toString(), QString::fromUtf8("a \"b\"\n\303\251 \\"));
        QCOMPARE(parseMi("~\"hi\\n\"").text, "hi\n");
        QCOMPARE(parseMi("~\"\\a7\\a\\n\"").text, "\a7\a\n");
        using Format = GdbSession::LogFormat;
        QCOMPARE(GdbSession::logFormat("a { b.c } is 5% {{x}} \\n {d[1]}"), (Format{{"a ", " is 5% {x} \\n ", ""}, {"b.c", "d[1]"}}));
        QCOMPARE(GdbSession::logFormat("plain"), (Format{{"plain"}, {}}));
        for (const char *odd : {"{", "}", "a {b", "a b}", "{}", "{ }", "{a{b}}"})
            QVERIFY(!GdbSession::logFormat(odd));
        for (const char *odd : {"", "(gdb)", "^", "5", "^done,", "^done,a", "^done,a=", "^done,a={", "^done,a=[x", "^done,a=\"x", "=x,a=[b=", "^done,a=[}", "^done,a={]"})
            parseMi(odd); // must not hang or crash
        QCOMPARE(miQuote("a\"b\\"), QString("\"a\\\"b\\\\\""));
    }
    void gdbPackets()
    {
        using namespace probe::rsp;
        QCOMPARE(frame("OK"), std::string("$OK#9a"));
        std::string buffer = frame("a}b#c$*d") + "$0* #7a$x#00$par", payload;
        QVERIFY(unframe(buffer, payload) == Parse::Packet);
        QCOMPARE(payload, std::string("a}b#c$*d"));
        QVERIFY(unframe(buffer, payload) == Parse::Packet); // run-length encoded
        QCOMPARE(payload, std::string("0000"));
        QVERIFY(unframe(buffer, payload) == Parse::Corrupt);
        QVERIFY(unframe(buffer, payload) == Parse::Incomplete);
        QCOMPARE(buffer, std::string("$par"));
        QCOMPARE(hex(unhex("00ff10")), std::string("00ff10"));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, unhex("zz"));
    }
    void csvSpeed()
    {
        History h;
        std::vector<Variable> vars;
        for (uint32_t i = 0; i < 8; i++)
            vars.push_back({"v" + std::to_string(i), 4 * i, i % 2 ? Type::F32 : Type::U32});
        h.setVariables(vars);
        std::vector<double> rows;
        for (int i = 0; i < 1 << 20; i++) {
            rows.push_back(i * 1e-4);
            for (int v = 0; v < 8; v++)
                rows.push_back(v % 2 ? double(float(std::sin(i + v))) : i * 1000.0);
        }
        h.append(vars, rows);
        QBuffer out;
        out.open(QIODevice::WriteOnly);
        QElapsedTimer t;
        t.start();
        QVERIFY(writeCsv(h, h.begin(), h.end(), out));
        qInfo("full history, 8 variables: %lld ms, %lld MB", t.elapsed(), out.size() >> 20);
    }

    void pauses()
    {
        QElapsedTimer t;
        t.start();
        for (int i = 0; i < 50; i++)
            probe::pauseFor(std::chrono::microseconds(1000));
        QVERIFY2(t.nsecsElapsed() >= 49'000'000 && t.nsecsElapsed() < 400'000'000, qPrintable(QString::number(t.nsecsElapsed())));
    }

    void refusedAccess()
    {
        using namespace probe;
        // A chip whose debug port answers, but not its access port, and later not some memory.
        struct Refusing : DapLink {
            std::string n = "chip";
            uint32_t id = 0x2BA01477, power = 0;
            bool locked = true, failed = false;
            int waits = 0;
            const std::string &name() const override { return n; }
            size_t packetSize() const override { return 512; }
            size_t packetCount() const override { return 1; }
            Bytes command(std::span<const uint8_t> r) override
            {
                if (r[0] == 0x02)
                    return {2, 1};
                if (r[0] != 0x05)
                    return {r[0], 0};
                Bytes out{5, 0, 1};
                uint32_t tar = 0;
                size_t at = 3;
                for (int i = 0; i < r[2]; i++) {
                    const uint8_t t = r[at++];
                    uint32_t v = 0;
                    if (!(t & 2)) {
                        std::memcpy(&v, &r[at], 4);
                        at += 4;
                        if (t == 0) // ABORT
                            failed = false;
                        if (t == 4)
                            power = v | v << 1;
                        if (t == 5)
                            tar = v;
                    }
                    const bool bad = (t & 1) && (locked || ((t & 0xD) == 0xD && tar >= 0x30000000));
                    if (bad || (failed && (t & 1))) {
                        failed = true;
                        out[2] = 4;
                        return out;
                    }
                    if (t & 2) {
                        v = t == 2 ? id : t == 6 ? power | (failed ? 0x20 : 0) : t == 0xF ? 0x24770011 : 0;
                        for (int b = 0; b < 4; b++)
                            out.push_back(uint8_t(v >> (8 * b)));
                    }
                    if ((t & 0xD) == 0xD)
                        tar += 4;
                    out[1]++;
                }
                return out;
            }
        } chip;
        const auto error = [](auto f) -> std::string {
            try {
                f();
            } catch (const std::exception &e) {
                return e.what();
            }
            return "";
        };
        const std::string refusal = error([&] { MemAp m(chip, 1000000); });
        QVERIFY2(refusal.find("access port 0: reading AP DRW/IDR failed: the chip answered FAULT") != std::string::npos, refusal.c_str());
        QVERIFY(refusal.find("Debug port ID 0x2ba01477, status 0xf0000000") != std::string::npos);
        chip.locked = false;
        MemAp m(chip, 1000000);
        QCOMPARE(error([&] { m.read32(0x30000010); }), "reading memory at 0x30000010 failed: the chip answered FAULT");
        QVERIFY(m.condition().find("access error") != std::string::npos);
        m.clearErrors();
        QCOMPARE(error([&] { m.write32(0x30000020, 1); }), "writing memory at 0x30000020 failed: the chip answered FAULT");
        m.clearErrors();
        const Memory::Op ops[] = {{0x20000000, 3}, {0x2FFFFFFC, 1}, {0x30000040, 2}};
        QCOMPARE(error([&] { m.batch(ops); }), "reading memory at 0x30000040 failed: the chip answered FAULT");
    }

    void findsAccessPort()
    {
        using namespace probe;
        // Knows SELECT, and has registers of access ports by the address that ADIv6 gives them, or
        // by port << 24 | register for ADIv5. Everything else faults.
        struct Ports : DapLink {
            std::string n = "ports";
            uint32_t id = 0x2BA01477, select = 0, base = 0, target = 0;
            std::map<uint32_t, uint32_t> registers; // to read
            uint32_t good = 0, tar = 0; // the port with a core: its SELECT
            uint32_t second = 0, csw = 0; // another one, which only takes non-secure accesses; 0: none
            bool on = true; // whether that core answers
            bool failed = false;
            const std::string &name() const override { return n; }
            size_t packetSize() const override { return 512; }
            size_t packetCount() const override { return 1; }
            Bytes command(std::span<const uint8_t> r) override
            {
                if (r[0] == 0x02)
                    return {2, 1};
                if (r[0] != 0x05)
                    return {r[0], 0};
                Bytes out{5, 0, 1};
                size_t at = 3;
                for (int i = 0; i < r[2]; i++) {
                    const uint8_t t = r[at++], reg = t & 0xC;
                    uint32_t v = 0;
                    const bool ap = t & 1, reading = t & 2;
                    if (!reading) {
                        std::memcpy(&v, &r[at], 4);
                        at += 4;
                    }
                    const uint32_t where = (select & ~0xFu) | reg;
                    const bool other = ap && second && select == second;
                    const bool main = (ap && select == good) || other;
                    if (other && !reading && reg == 0)
                        csw = v;
                    if (other && reg == 0xC && !(on && csw >> 30 & 1)) {
                        failed = true;
                        out[2] = 4;
                        return out;
                    }
                    if ((failed && (ap || (t == 8))) || (ap && !main && !registers.contains(where))) {
                        failed = true;
                        out[2] = 4;
                        return out;
                    }
                    if (t == 0)
                        failed = false;
                    if (t == 8)
                        select = v;
                    if (main && !reading && reg == 4)
                        tar = v;
                    if (reading) {
                        v = t == 2 ? ((select & 0xF) == 2 ? base : id) : t == 6 ? ((select & 0xF) == 2 ? target : 0xF0000000)
                            : main ? (reg == 0xC ? (tar == 0xE000ED00 ? 0x410FD214 : tar + 1) : 0) : ap ? registers[where] : 0;
                        for (int b = 0; b < 4; b++)
                            out.push_back(uint8_t(v >> (8 * b)));
                    }
                    out[1]++;
                }
                return out;
            }
        };
        {
            Ports chip; // port 0 refuses, 1 is no memory port, 2 has memory but no core
            chip.registers = {{0x010000FC, 0x002A0000}, {0x020000FC, 0x54770002}, {0x030000FC, 0x84770001}};
            chip.good = 0x03000000;
            MemAp m(chip, 1000000);
            QCOMPARE(m.read32(0x20000000), 0x20000001u);
            m.reconnect();
            QCOMPARE(m.apIdr(), 0x84770001u);
        }
        {
            Ports chip; // two cores and a mailbox, as the MCX N has them
            chip.registers = {{0x000000FC, 0x84770001}, {0x010000FC, 0x84770001}, {0x020000FC, 0x002A0000}};
            chip.good = 0;
            chip.second = 0x01000000;
            QCOMPARE(MemAp(chip, 1000000).read32(0x20000000), 0x20000001u);
            QCOMPARE(chip.select, 0u);
            MemAp m(chip, 1000000, 1);
            QCOMPARE(m.read32(0x20000000), 0x20000001u);
            QCOMPARE(m.readUnit(0x20000000, 1), 1u);
            m.reconnect();
            QCOMPARE(m.read32(0x20000000), 0x20000001u);
            QCOMPARE(chip.select, 0x01000000u);
            QVERIFY(!m.openMailbox()); // which would reset the chip
            const auto problem = [&](unsigned core) -> std::string {
                try {
                    MemAp none(chip, 1000000, core);
                } catch (const CoreOff &e) {
                    return std::string("off: ") + e.what();
                } catch (const std::exception &e) {
                    return e.what();
                }
                return "";
            };
            QVERIFY2(problem(2).starts_with("there is no core 2: only cores 0 to 1 were found"), problem(2).c_str());
            chip.on = false;
            QVERIFY2(problem(1).starts_with("off: core 1 is not running, as its access port 1 does not answer"), problem(1).c_str());
            chip.registers.erase(0x010000FC);
            chip.second = 0;
            QVERIFY2(problem(1).starts_with("there is no core 1: only core 0 was found"), problem(1).c_str());
        }
        {
            // An RP2040: two debug ports on the same wires, and one for rescue. They sleep until they are woken, and all listen until one is picked.
            struct Shared : DapLink {
                std::string n = "shared";
                Ports cores[2];
                enum { All = 2 };
                int picked = -1, woken = 0;
                bool held = false; // in reset, by the port for rescue
                bool awake = false, there = true;
                const std::string &name() const override { return n; }
                size_t packetSize() const override { return 512; }
                size_t packetCount() const override { return 1; }
                Bytes command(std::span<const uint8_t> r) override
                {
                    if (r[0] == 0x12) {
                        const uint8_t alert[] = {0x92, 0xF3, 0x09, 0x62, 0x95, 0x2D, 0x85, 0x86, 0xE9, 0xAF, 0xDD, 0xE3, 0xA2, 0x0E, 0xBC, 0x19, 0xA0};
                        if (std::search(r.begin(), r.end(), std::begin(alert), std::end(alert)) != r.end())
                            awake = true, woken++;
                        picked = awake && there ? All : -1;
                        return {0x12, 0};
                    }
                    if (r[0] == 0x1D) {
                        const uint8_t one[] = {0x1D, 3, 8, 0x99, 0x85, 33, 0x27, 0x29, 0x00, 0x01, 0}, two[] = {0x1D, 3, 8, 0x99, 0x85, 33, 0x27, 0x29, 0x00, 0x11, 1};
                        picked = awake && there ? std::equal(r.begin(), r.end(), std::begin(one), std::end(one)) ? 0 : std::equal(r.begin(), r.end(), std::begin(two), std::end(two)) ? 1 : -1 : -1;
                        return {0x1D, 0, 0x1F};
                    }
                    if (r[0] == 0x05 && picked == All && r[3] == 4)
                        held = true;
                    if (r[0] == 0x05 && (picked < 0 || held))
                        return {5, 0, 7};
                    return cores[picked == 1].command(r);
                }
            } chip;
            for (Ports &p : chip.cores) {
                p.id = 0x0BC12477;
                p.target = 0x01002927;
                p.registers = {{0xFC, 0x04770031}};
            }
            chip.cores[1].registers[0xFC] = 0x14770031; // to tell them apart
            MemAp first(chip, 1000000);
            QVERIFY(first.dpIdr() == 0x0BC12477 && first.apIdr() == 0x04770031 && first.read32(0x20000000) == 0x20000001u);
            MemAp m(chip, 1000000, 1);
            QVERIFY(m.apIdr() == 0x14770031 && m.read32(0x20000000) == 0x20000001u);
            QVERIFY(chip.awake); // from the first time
            QCOMPARE(MemAp(chip, 1000000).apIdr(), 0x04770031u);
            QVERIFY(!chip.held);
            chip.awake = false; // its power was off
            chip.woken = 0;
            m.reconnect();
            QVERIFY(m.apIdr() == 0x14770031 && chip.woken == 1); // at once
            const auto problem = [&](unsigned core) -> std::string {
                try {
                    MemAp none(chip, 1000000, core);
                } catch (const std::exception &e) {
                    return e.what();
                }
                return "";
            };
            QVERIFY2(problem(2).starts_with("there is no core 2: the RP2040 has 0 and 1"), problem(2).c_str());
            QVERIFY(!chip.held);
            chip.there = false;
            QVERIFY2(problem(0).starts_with("the chip does not answer the probe."), problem(0).c_str());
        }
        {
            Ports chip; // the same debug port, but alone, and it does not listen to names
            chip.id = 0x0BC12477;
            chip.target = 0x04700041;
            chip.registers = {{0x000000FC, 0x84770001}, {0x010000FC, 0x84770001}};
            chip.second = 0x01000000;
            QCOMPARE(MemAp(chip, 1000000, 1).read32(0x20000000), 0x20000001u); // on a port, not by name
        }
        {
            Ports chip; // ADIv6: a ROM table that names another one, which has the port
            chip.id = 0x4C013477;
            chip.base = 0x1001;
            chip.registers = {{0x1FBC, 0x47700AF7}, {0x1FF4, 0x90}, {0x1000, 0x2002}, {0x1004, 0x3003}, {0x1008, 0x7003}, {0x100C, 0},
                              {0x4FBC, 0x47700AF7}, {0x4FF4, 0x90}, {0x4000, 0x2003}, {0x4004, 0},
                              {0x6FBC, 0x47700A17}, {0x6FF4, 0x90}, {0x6DFC, 0x34770008}};
            chip.good = 0x6D00;
            MemAp m(chip, 1000000);
            QCOMPARE(m.read32(0x20000000), 0x20000001u);
            QVERIFY(!m.openMailbox());
            chip.base = 0;
            try {
                MemAp none(chip, 1000000);
                QFAIL("found a port");
            } catch (const std::exception &e) {
                QVERIFY2(std::string(e.what()).find("no access ports in the ROM table") != std::string::npos, e.what());
            }
        }
    }

    void alignsSwdBits()
    {
        using namespace probe;
        struct Wire : SwdBits {
            std::string n = "wire";
            int skew = 0;
            bool silent = false;
            const std::string &name() const override { return n; }
            void holdReset(bool) override { }
            void setSpeed(uint32_t) override { }
            Bytes shift(const Bytes &drive, const Bytes &out, size_t bits) override
            {
                std::vector<bool> line(bits);
                for (size_t i = 0; i < bits; i++)
                    line[i] = drive[i / 8] >> (i % 8) & 1 ? out[i / 8] >> (i % 8) & 1 : silent;
                const uint32_t id = 0x0BC11477; // of a Kinetis KM
                if (!silent) {
                    line[9] = true;
                    for (int i = 0; i < 32; i++)
                        line[size_t(12 + i)] = id >> i & 1;
                    line[44] = std::popcount(id) & 1;
                }
                Bytes in(bits / 8 + 1);
                for (int i = 0; i < int(bits); i++)
                    if (const int from = i - skew; from >= 0 && from < int(bits) && line[size_t(from)])
                        in[size_t(i / 8)] |= uint8_t(1 << (i % 8));
                return in;
            }
        };
        const uint8_t request[] = {5, 0, 1, 2};
        for (const int skew : {0, -1, 1, -2, 2, 0}) {
            Wire wire;
            wire.skew = skew;
            for (int again = 0; again < 2; again++)
                QCOMPARE(wire.command(request), (Bytes{5, 1, 1, 0x77, 0x14, 0xC1, 0x0B}));
        }
        Wire wire;
        wire.silent = true;
        QCOMPARE(wire.command(request)[2], uint8_t(7));
    }

    void log()
    {
        using namespace probe;
        (void)takeLog();
        for (int i = 0; i < 100; i++)
            logProblem("again");
        probe::log("other");
        probe::log("other");
        auto all = takeLog();
        QCOMPARE(all.size(), size_t(3));
        QVERIFY(all[0].text == "again" && all[0].problem && all[1].text == "other" && !all[2].problem);
        for (int i = 0; i < 5000; i++)
            logProblem(std::to_string(i));
        all = takeLog();
        QVERIFY(all.size() <= 2000 && all.back().text == "4999" && takeLog().empty());
    }

    void serverThatIsWrongAboutTheCore()
    {
        using namespace probe;
        for (const bool byCommand : {true, false}) {
            FakeGdbServer server;
            server.halts = byCommand;
            server.resets = false;
            const uint16_t port = server.start();
            {
                GdbRemote remote("localhost", port);
                remote.halt();
                QVERIFY(!server.running && !server.loose);
                server.loose = true; // it runs again, and nobody says so
                remote.halt();
                QVERIFY(!server.loose);
                remote.reset(true);
                QVERIFY(!server.loose && remote.state() == RunControl::State::Halted);
            }
            server.stop();
        }
        {
            FakeGdbServer server;
            server.deaf = true;
            const uint16_t port = server.start();
            {
                GdbRemote remote("localhost", port);
                remote.halt();
                QVERIFY(!server.loose && remote.state() == RunControl::State::Halted);
            }
            server.stop();
        }
        for (const bool plain : {true, false}) { // whether it only knows "reset"
            FakeGdbServer server;
            server.plainReset = plain;
            server.pc = 0x5000;
            server.resetTo = 0x100;
            const uint16_t port = server.start();
            {
                GdbRemote remote("localhost", port);
                remote.halt();
                remote.setEntry(0x100);
                remote.reset(true);
                QCOMPARE(remote.readRegister(15), 0x100u);
                QCOMPARE(remote.state(), RunControl::State::Halted);
            }
            server.stop();
            QCOMPARE(std::count(server.commands.begin(), server.commands.end(), "reset"), plain ? 1 : 0);
        }
        FakeGdbServer server;
        server.imagines = true;
        const uint16_t port = server.start();
        (void)takeLog();
        {
            GdbRemote remote("localhost", port);
            for (int i = 0; i < 20; i++) {
                QCOMPARE(remote.state(), RunControl::State::Running);
                QTest::qWait(5);
            }
            remote.halt();
            QVERIFY(remote.state() == RunControl::State::Halted && !server.running);
        }
        server.stop();
        const auto all = takeLog();
        QVERIFY(std::any_of(all.begin(), all.end(), [](const auto &e) { return e.text.find("T05") != std::string::npos && e.text.find("packets") != std::string::npos; }));
    }

    // LinkServer with --attach is one. What only takes reading has to work.
    void serverThatOnlyReads()
    {
        using namespace probe;
        FakeGdbServer server;
        server.readOnly = true;
        server.counter = 0x20000010;
        const uint16_t port = server.start();
        {
            GdbRemote remote("localhost", port);
            QVERIFY(remote.liveReads());
            QVERIFY_THROWS_EXCEPTION(ReadOnly, remote.write32(0x20000000, 1));
            const Memory::Op op{0x20000000, 1, true, 1};
            QVERIFY_THROWS_EXCEPTION(ReadOnly, remote.batch({&op, 1}));
            remote.halt();
            QVERIFY(remote.state() == RunControl::State::Halted);
            remote.resume();
        }
        {
            LiveSampler sampler;
            LiveSampler::Config config;
            config.endpoint.kind = Endpoint::Kind::GdbServer;
            config.endpoint.port = port;
            sampler.start(config);
            QTRY_COMPARE_WITH_TIMEOUT(sampler.status().state, LiveSampler::State::Running, 8000);
            sampler.setVariables({{"counter", 0x20000010, {}}});
            bool any = false;
            QTRY_VERIFY_WITH_TIMEOUT(any = any || !sampler.poll().empty(), 5000);
            sampler.stop();
        }
        server.stop();
        for (const auto &e : server.complaints)
            QFAIL(e.c_str());
    }

    void registersTogether()
    {
        using namespace probe;
        for (const bool mixedUp : {false, true}) {
            FakeGdbServer server;
            server.describes = true;
            server.mixedUp = mixedUp;
            server.pc = 0x1234;
            const uint16_t port = server.start();
            {
                GdbRemote remote("localhost", port);
                remote.halt();
                const std::vector<uint8_t> numbers{0, 12, 13, 14, 15, 16, 20, 64, 65};
                const std::vector<uint32_t> right{0x10101010, 0x1C1C1C1C, 0x1D1D1D1D, 0x1E1E1E1E, 0x1234, 0x20202020, 0x23, 0x24242424, 0x24242424};
                QCOMPARE(remote.readRegisters(numbers), right);
                const int before = server.single;
                server.pc = 0x1236;
                auto next = right;
                next[4] = 0x1236;
                QCOMPARE(remote.readRegisters(numbers), next);
                QCOMPARE(server.single - before, mixedUp ? 3 : 0); // primask, and d0 for each half
                server.pc = 0x1238; // nothing is kept for later
                QCOMPARE(remote.readRegister(15), 0x1238u);
            }
            server.stop();
        }
    }

    void serverWithoutReset()
    {
        using namespace probe;
        FakeGdbServer server;
        server.noReset = true;
        server.pc = 0x5000;
        server.resetTo = 0x100;
        const uint16_t port = server.start();
        {
            GdbRemote remote("localhost", port);
            remote.halt();
            QVERIFY_THROWS_EXCEPTION(std::runtime_error, remote.reset(true)); // where to stop is not known
            QCOMPARE(server.pc, 0x5000u);
            remote.setEntry(0x100);
            remote.reset(true);
            QCOMPARE(remote.readRegister(15), 0x100u);
            QCOMPARE(remote.state(), RunControl::State::Halted);
            remote.reset(false);
            QCOMPARE(remote.state(), RunControl::State::Running);
            QVERIFY_THROWS_EXCEPTION(std::runtime_error, remote.eraseFlash(0x1000, 0x1000));
        }
        {
            GdbRemote remote("localhost", port); // before programming, it does without
            server.pc = 0x5000;
            remote.halt();
            remote.setEntry(0x100);
            QVERIFY_THROWS_EXCEPTION(std::runtime_error, remote.resetByServer());
            QCOMPARE(server.pc, 0x5000u);
            remote.eraseFlash(0x1000, 0x1000);
        }
        server.stop();
        QCOMPARE(server.erased.load(), 0x1000);
    }

    void codeOfLines()
    {
        const auto is = [](const std::string &f) { return f.ends_with("one.c"); };
        const std::string elf = TEST_DATA "/definitions/dwarf4.elf";
        const auto code = probe::codeOfFile(elf, is);
        QCOMPARE(code.at(11), (probe::CodeRanges{{0x10000, 0x1000a}}));
        QCOMPARE(code.at(13), (probe::CodeRanges{{0x1000a, 0x10010}})); // without the constant behind it
        QVERIFY(code.at(17).size() > 1 && !code.contains(14)); // a loop, and nothing
        QVERIFY(probe::codeOfFile(elf, [](const std::string &) { return false; }).empty());
        QVERIFY(probe::codeOfFile("/nowhere", is).empty());
        const auto constants = probe::readConstants(elf);
        QVERIFY(!constants.empty() && constants[0] == std::pair(0x10010u, 0x10014u));
    }

    void instructionText()
    {
        const auto all = Instructions::parse("Dump of assembler code from 0x10000 to 0x1000a:\n"
                                             "   0x00010000 <helper+0>:\t03 4a\tldr\tr2, [pc, #12]\t@ (0x10010 <helper+16>)\n"
                                             "=> 0x00010004 <A<int>::f(std::vector<int>)+4>:\t00 eb 40 00\tadd.w\tr0, r3, r0, lsl #1\n"
                                             "   0x0001000c:\t70 47\tbx\tlr\nEnd of assembler dump.\n");
        QCOMPARE(all.size(), 3u);
        QVERIFY(all[0].address == 0x10000 && all[0].function == "helper" && all[0].code == "03 4a" && all[0].text.startsWith("ldr\tr2"));
        QVERIFY(all[1].address == 0x10004 && all[1].function == "A<int>::f(std::vector<int>)");
        QVERIFY(all[2].function.isEmpty() && all[2].text == "bx\tlr");
    }

    void swoPackets()
    {
        using Kind = probe::SwoItem::Kind;
        // As the MCXN947 sent them: samples of the program counter, "abc!" and the tick's interrupt.
        const probe::Bytes bytes{0x17, 0xb8, 0x01, 0x02, 0x20, 0xc0, 0xff, 0x3f, 0x03, 0x61, 0x62, 0x63, 0x21, 0xc0, 0xe4, 0x03, 0x0e, 0x0f, 0x10, 0xc0, 0x9a, 0x21,
                                 0x0e, 0x0f, 0x20, 0x0e, 0x00, 0x30, 0x30, 0, 0, 0, 0, 0, 0x80, 0x09, 0x58, 0x70, 0x15, 0x00, 0x10};
        const auto check = [&](const std::vector<probe::SwoItem> &all, uint64_t start) {
            QCOMPARE(all.size(), 8u);
            QVERIFY(all[0].kind == Kind::Pc && all[0].value == 0x200201b8 && all[0].cycles == start + 8192);
            QVERIFY(all[1].kind == Kind::Text && all[1].id == 0 && all[1].size == 4 && all[1].value == 0x21636261 && all[1].cycles == start + 8192 + 485);
            QVERIFY(all[2].kind == Kind::Enter && all[2].id == 15 && all[2].cycles == start + 8677 + 4251);
            QVERIFY(all[3].kind == Kind::Exit && all[3].id == 15 && all[4].kind == Kind::Return && all[4].id == 0 && all[4].cycles == start + 12928 + 4);
            QVERIFY(all[5].kind == Kind::Text && all[5].id == 1 && all[6].kind == Kind::Overflow && all[7].kind == Kind::Asleep && all[7].cycles == start + 12932 + 2);
        };
        for (size_t cut = 0; cut <= bytes.size(); cut++) { // anywhere
            probe::SwoDecoder decoder;
            std::vector<probe::SwoItem> all;
            decoder.feed(std::span(bytes).first(cut), all);
            decoder.feed(std::span(bytes).subspan(cut), all);
            check(all, 0);
            QCOMPARE(decoder.skipped(), 0u);
        }
        // Writes to variables, as the MCXN947 sent them: 4 bytes to the one of watchpoint 0, and where that came from. Then one byte of watchpoint 3.
        probe::SwoDecoder traced;
        std::vector<probe::SwoItem> writes;
        traced.feed(probe::Bytes{0x8f, 0x69, 0xd9, 0x06, 0x00, 0xc0, 0xbf, 0x25, 0x47, 0x24, 0x02, 0x02, 0x20, 0x8f, 0x6a, 0xd9, 0x06, 0x00, 0xbd, 0x07, 0xc0, 0xbf, 0x25}, writes);
        QCOMPARE(writes.size(), 3u);
        QVERIFY(writes[0].kind == Kind::Write && writes[0].id == 0 && writes[0].size == 4 && writes[0].value == 0x6d969 && writes[0].cycles == 4800);
        QVERIFY(writes[1].kind == Kind::Write && writes[1].value == 0x6d96a && writes[2].id == 3 && writes[2].size == 1 && writes[2].value == 7 && writes[2].cycles == 9600);
        QCOMPARE(traced.skipped(), 0u);
        // After a loss it goes on at the next synchronisation, and says so.
        probe::SwoDecoder decoder;
        std::vector<probe::SwoItem> all;
        decoder.lost();
        decoder.feed(std::span(bytes).subspan(3), all);
        QVERIFY(all.size() == 4 && all[0].kind == Kind::Lost && all[1].id == 1 && decoder.skipped() > 0);
        // Nonsense does not stop it, and nor does it pile up without time stamps.
        probe::SwoDecoder random;
        all.clear();
        uint32_t x = 1;
        probe::Bytes noise(200'000);
        for (auto &b : noise)
            b = uint8_t((x = x * 1664525 + 1013904223) >> 24);
        random.feed(noise, all);
        probe::SwoDecoder timeless;
        all.clear();
        timeless.feed(probe::Bytes(100'000, 0x01), all);
        QVERIFY(all.size() > 30'000);
    }

    void swoSettings()
    {
        using W = std::vector<std::pair<uint32_t, uint32_t>>;
        QCOMPARE(probe::parseWrites("0x40000268 = 0x0 # clock\n\n  1024=12\n"), (W{{0x40000268, 0}, {1024, 12}}));
        for (const char *wrong : {"0x40000268", "0x40000269 = 1", "x = 1", "4 = 1 2", "4 = 0x100000000", "4 = -1"})
            QVERIFY_THROWS_EXCEPTION(std::runtime_error, probe::parseWrites(wrong));
        for (const double hz : {12e6, 48e6, 150e6, 600e6})
            for (const uint32_t baud : {500'000u, 2'000'000u, 8'000'000u}) {
                const auto [cycles, bits] = probe::SwoSetup::interval(hz, baud, false);
                QCOMPARE(cycles, (bits >> 9 & 1 ? 1024 : 64) * ((bits >> 1 & 15) + 1));
                QVERIFY(hz / cycles * 80 <= 0.4 * baud || cycles == 16384);
            }
    }

    void faultBits()
    {
        const auto names = [](const char *of, uint32_t value) {
            QString all;
            for (const auto &b : probe::faultBits(of, value))
                all += QString::fromStdString(b.name) + ' ';
            return all;
        };
        QCOMPARE(names("CFSR", 0x02008200), "PRECISERR BFARVALID DIVBYZERO ");
        QCOMPARE(names("HFSR", 1u << 30), "FORCED ");
        QVERIFY(names("CFSR", 0).isEmpty() && names("SFSR", 0x48) == "AUVIOL SFARVALID ");
    }

    // Two builds that start with the same code, but differ further on.
    void anotherBuild()
    {
        using namespace probe;
        const auto p = probe::readProgram(TEST_DATA "/definitions/dwarf4.elf");
        QVERIFY(p.spots.size() >= 64 && p.spots.back().first > p.codeAddress + 256);
        FakeGdbServer server;
        const auto put = [&](uint32_t address, uint32_t word) { std::memcpy(&server.flash.at(address), &word, 4); };
        for (const auto &s : probe::readImage(TEST_DATA "/definitions/dwarf4.elf").segments)
            if (s.address < server.flash.size())
                std::copy(s.data.begin(), s.data.end(), server.flash.begin() + s.address);
        LiveSampler::Config config;
        config.endpoint.kind = Endpoint::Kind::GdbServer;
        config.endpoint.port = server.start();
        config.codeAddress = p.codeAddress;
        config.code = p.code;
        config.spots = p.spots;
        for (const bool same : {true, false}) {
            if (!same)
                put(p.spots.back().first, ~p.spots.back().second);
            LiveSampler sampler;
            sampler.start(config);
            QTRY_COMPARE_WITH_TIMEOUT(sampler.status().state, LiveSampler::State::Running, 8000);
            QCOMPARE(sampler.status().programMismatch, !same);
        }
    }

    void flashThroughServer()
    {
        using namespace probe;
        // Across both banks, with every byte that needs escaping, and into RAM.
        ProgramImage image;
        Bytes code(0x4800);
        for (size_t i = 0; i < code.size(); i++)
            code[i] = uint8_t(i * 7 + i / 256);
        std::fill_n(code.begin() + 0x1000, 0x1000, 0xFF); // a whole empty sector
        image.segments = {{0xE400, code}, {0x20000100, Bytes(300, 0x42)}};
        std::vector<FlashAlgorithm> own; // for when the server cannot do it
        const auto run = [&](FakeGdbServer &server, ProgramProgress &progress) -> std::string {
            const uint16_t port = server.start();
            std::string error;
            try {
                GdbRemote remote("localhost", port);
                const auto result = programTarget(remote, remote, own, image, AfterProgram::Run, progress);
                error = QStringLiteral("%1 of %2").arg(result.written).arg(result.sectors).toStdString();
            } catch (const std::exception &e) {
                error = e.what();
            }
            server.stop();
            return error;
        };
        for (const bool off : {false, true})
            for (const size_t packet : {size_t(0x200), size_t(0x4000)}) {
                FakeGdbServer server;
                server.puttingOff = off;
                server.packetSize = packet;
                server.mostRead = off ? 100 : 0xFFFF;
                Bytes wanted = server.flash;
                std::copy(code.begin(), code.end(), wanted.begin() + 0xE400);
                std::copy_n(code.begin() + 0x1C00, 0x2000, server.flash.begin() + 0x10000); // this sector is right already
                ProgramProgress progress;
                QCOMPARE(run(server, progress), "3 of 4"); // two of 4 KB, and two of 8 KB
                QVERIFY(server.flash == wanted); // and what else is in those sectors is still there
                QVERIFY(server.ram[0x100] == 0x42 && server.ram[0x22B] == 0x42 && server.ram[0x22C] == 0);
                QCOMPARE(server.erased.load(), 0x4000);
                QCOMPARE(server.written.load(), 0x4000);
                QCOMPARE(server.done.load(), 1);
                QVERIFY(server.complaints.empty());
                QVERIFY(std::count(server.commands.begin(), server.commands.end(), "flash_load_option no_mass_at_0") == 1);

                FakeGdbServer again; // which finds nothing to do
                again.flash = server.flash;
                QCOMPARE(run(again, progress), "0 of 4");
                QVERIFY(again.erased == 0 && again.written == 0 && again.done == 0);
            }

        const auto fails = [&](const std::function<void(FakeGdbServer &)> &change) {
            FakeGdbServer server;
            change(server);
            ProgramProgress progress;
            return QString::fromStdString(run(server, progress));
        };
        QVERIFY(fails([](auto &s) { s.map = false; }).contains("does not program flash"));
        QVERIFY(fails([](auto &s) { s.refusing = true; }).contains("could not write the flash at 0x0000e000 (E.memtype)"));
        QVERIFY(fails([](auto &s) { s.refusing = s.puttingOff = true; }).contains("could not program the flash (E01)"));
        QVERIFY(fails([](auto &s) { s.lying = true; }).contains("does not hold what was written"));
        image.segments[0].address = 0x1E000; // beyond the end
        QVERIFY(fails([](auto &) {}).contains("knows no flash"));
        image.segments[0].address = 0xE400;

        // SEGGER's, without knowing the chip.
        for (const size_t packet : {size_t(0x400), size_t(0x4000)}) {
            FakeGdbServer server;
            server.segger = server.plainReset = true;
            server.packetSize = packet;
            Bytes wanted = server.flash;
            std::copy(code.begin(), code.end(), wanted.begin() + 0xE400);
            ProgramProgress progress;
            QCOMPARE(run(server, progress), "5 of 5"); // of 4 KB
            QVERIFY(server.flash == wanted && server.ram[0x100] == 0x42);
            QCOMPARE(server.written.load(), 0x5000);
            QVERIFY(server.complaints.empty() && server.done == 0 && server.erased == 0);
            FakeGdbServer again;
            again.segger = true;
            again.flash = wanted;
            QCOMPARE(run(again, progress), "5 of 5"); // it compares by itself
            QVERIFY(again.flash == wanted);
            QVERIFY(again.flashRead < 0x5000 + 2 * 0x1000 + 64); // we check once, and look at the two ends before
        }
        { // It repeats an old value of the cycle counter if it is asked for just that.
            FakeGdbServer server;
            server.segger = true;
            GdbRemote remote("localhost", server.start());
            const uint32_t before = remote.read32(0xE0001004);
            const Memory::Op ops[] = {{0xE0001004}, {0x20000000}, {0xE0001004}};
            const auto after = remote.batch(ops);
            QVERIFY(after.size() == 3 && after[0] == before + 1000 && after[2] == before + 2000);
        }
        // An application after a bootloader that takes its time, and one that does not get to main.
        for (const bool arrives : {true, false}) {
            FakeGdbServer server;
            server.segger = server.plainReset = true;
            const auto table = [](Bytes &to, size_t at, uint32_t stack, uint32_t entry) {
                for (int i = 0; i < 4; i++)
                    to[at + size_t(i)] = uint8_t(stack >> 8 * i), to[at + 4 + size_t(i)] = uint8_t(entry >> 8 * i);
            };
            table(server.flash, 0, 0x20001000, 0x615);
            server.pc = server.resetTo = 0x614;
            server.mainAt = 0x10400;
            server.mainMs = arrives ? 300 : 60'000;
            ProgramImage app;
            app.segments = {{0x10000, Bytes(0x1800, 0x42)}};
            table(app.segments[0].data, 0, 0x20001000, 0x1027D);
            app.entry = 0x1027C;
            app.main = 0x10400;
            GdbRemote remote("localhost", server.start());
            ProgramProgress progress;
            std::thread user([&] {
                for (int i = 0; i < 400 && !(server.running && server.done == 0 && server.written >= 0x2000 && server.jumps == 0 && !arrives); i++)
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                progress.cancel = !arrives; // tired of waiting
            });
            const auto result = programTarget(remote, remote, {}, app, AfterProgram::StopAtMain, progress);
            user.join();
            QVERIFY(result.byServer && std::equal(app.segments[0].data.begin(), app.segments[0].data.end(), server.flash.begin() + 0x10000));
            QCOMPARE(server.jumps.load(), 0); // not past the bootloader
            QVERIFY(arrives ? result.mainAfter == 0 && server.pc == 0x10400 : result.mainAfter == 10 && server.running);
        }
        {
            FlashAlgorithm &a = own.emplace_back();
            a.name = "nothing";
            a.size = 0x20000;
            a.code = Bytes(16);
            a.ramStart = 0x20000000;
            a.ramSize = 0x8000;
            a.pageSize = 256;
            a.sectors = {{0, 0x1000}};
            FakeGdbServer slow; // takes it all, and then says nothing for longer than most requests may take
            slow.segger = true;
            slow.busyMs = 5000;
            Bytes wanted = slow.flash;
            std::copy(code.begin(), code.end(), wanted.begin() + 0xE400);
            ProgramProgress progress;
            const auto done = run(slow, progress);
            QVERIFY2(done == "5 of 5" && slow.flash == wanted, done.c_str());
            FakeGdbServer stuck; // and longer than that much could take
            stuck.segger = true;
            stuck.busyMs = 60'000;
            const int patience = std::exchange(GdbRemote::patienceMs, 0);
            const auto text = run(stuck, progress);
            GdbRemote::patienceMs = patience;
            QVERIFY2(text.find("did not answer for 5 s") != std::string::npos, text.c_str());
            QCOMPARE(stuck.commands.size(), stuck.commandsBefore.load()); // no reset, nor our own routines
            own.clear();
        }
        QVERIFY(fails([](auto &s) { s.segger = s.refusing = true; }).contains("could not write the flash at 0x0000e000 (E01)"));
        QVERIFY(fails([](auto &s) { s.segger = s.lying = true; }).contains("does not hold it"));

        // Cancelled: what was sent so far must not turn up in the next attempt.
        FakeGdbServer server;
        server.puttingOff = true;
        server.packetSize = 0x80; // many of them, to be in time
        ProgramProgress progress;
        std::thread user([&] {
            while (server.written == 0)
                std::this_thread::yield();
            progress.cancel = true;
        });
        const auto text = run(server, progress);
        user.join();
        QVERIFY2(text.find("cancelled") != std::string::npos, text.c_str());
        QCOMPARE(server.done.load(), 1);
    }

    void sockets()
    {
        using probe::TcpSocket;
        TcpSocket listener = TcpSocket::listen(0);
        const uint16_t port = listener.port();
        QVERIFY(port > 0);
        QVERIFY(!listener.accept(10));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, TcpSocket::listen(port)); // taken

        { // The other side waits for an acknowledgement before its second reply, which must not take 40 ms.
            TcpSocket waiting = TcpSocket::listen(0);
            const uint16_t there = waiting.port();
            const auto raw = socket(AF_INET, SOCK_STREAM, 0);
            sockaddr_in address{};
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            address.sin_port = htons(there);
            QCOMPARE(::connect(raw, reinterpret_cast<sockaddr *>(&address), sizeof address), 0);
            TcpSocket us = waiting.accept(3000);
            QElapsedTimer timer;
            timer.start();
            char buffer[16];
            for (int i = 0; i < 100; i++) {
                us.send("ask", 1000);
                QVERIFY(recv(raw, buffer, sizeof buffer, 0) > 0);
                QCOMPARE(::send(raw, "one", 3, 0), 3);
                QCOMPARE(::send(raw, "two", 3, 0), 3);
                for (size_t got = 0; got < 6;)
                    got += us.receive(buffer, sizeof buffer, 1000).value().size();
            }
            closesocket(raw);
            qInfo("100 times two replies: %lld ms", timer.elapsed());
            bool can = true;
#ifdef _WIN32 // Wine cannot do it
            const auto trial = socket(AF_INET, SOCK_STREAM, 0);
            TCP_ACK_FREQUENCY_PARAMETERS every{1};
            DWORD none = 0;
            can = WSAIoctl(trial, SIO_TCP_SET_ACK_FREQUENCY, &every, sizeof every, nullptr, 0, &none, nullptr, nullptr) == 0;
            closesocket(trial);
            if (!can)
                qInfo("This system does not let us acknowledge at once");
#endif
            QVERIFY2(!can || timer.elapsed() < 1000, qPrintable(QString::number(timer.elapsed())));
        }

        TcpSocket a = TcpSocket::connect("localhost", port, 3000), b = listener.accept(3000);
        QVERIFY(a && b);
        char buffer[4096];
        QElapsedTimer t;
        t.start();
        QVERIFY(!b.receive(buffer, sizeof buffer, 50));
        QVERIFY(t.elapsed() >= 45 && t.elapsed() < 1000);

        // More than fits in between, so that sending has to wait.
        std::string sent(20'000'000, 0), got;
        for (size_t i = 0; i < sent.size(); i++)
            sent[i] = char(i * 7 + i / 251);
        std::thread sender([&] { a.send(sent, 5000); });
        while (got.size() < sent.size()) {
            const auto some = b.receive(buffer, sizeof buffer, 5000);
            if (!some)
                break;
            got += *some;
        }
        sender.join();
        QVERIFY(got == sent);

        t.start(); // nothing may hold back small ones
        for (int i = 0; i < 200; i++) {
            a.send("?", 1000);
            QCOMPARE(*b.receive(buffer, sizeof buffer, 1000), "?");
            b.send("!", 1000);
            QCOMPARE(*a.receive(buffer, sizeof buffer, 1000), "!");
        }
        qInfo("200 round trips in %lld ms", t.elapsed());
        QVERIFY(t.elapsed() < 1000);

        QVERIFY_THROWS_EXCEPTION(std::runtime_error, for (int i = 0; i < 100; i++) a.send(std::string(1'000'000, 'x'), 100)); // nobody reads
        a = TcpSocket();
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, for (;;) if (!b.receive(buffer, sizeof buffer, 1000)) break);
        b = TcpSocket();
        listener = TcpSocket();
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, TcpSocket::connect("127.0.0.1", port, 3000)); // refused
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, TcpSocket::connect("no-such-host.invalid", 1, 3000));
    }

    void tidyPaths_data()
    {
        QTest::addColumn<QString>("raw");
        QTest::addColumn<QString>("tidy");
        QTest::newRow("posix") << "/home/dev/fw/build/../src/main.c" << "/home/dev/fw/src/main.c";
        QTest::newRow("windows") << "c:\\fw\\build\\..\\src\\main.c" << "C:/fw/src/main.c";
        QTest::newRow("glued") << "C:\\fw\\build/C:\\fw\\src\\main.c" << "C:/fw/src/main.c";
        QTest::newRow("glued to a folder here") << "/home/me/D:/a/b.c" << "D:/a/b.c";
        QTest::newRow("glued relative") << "C:\\fw\\build/..\\src\\main.c" << "C:/fw/src/main.c";
        QTest::newRow("relative") << "./src/main.c" << "src/main.c";
#ifndef Q_OS_WIN // where that is not possible
        QTest::newRow("backslash in a name here") << "/home/me/a\\b.c" << "/home/me/a\\b.c";
#endif
        QTest::newRow("empty") << "" << "";
#ifdef Q_OS_WIN
        QTest::newRow("drive") << "C:\\" << "C:/";
#else
        QTest::newRow("drive") << "C:\\" << "C:";
#endif
    }
    void tidyPaths()
    {
        QFETCH(QString, raw);
        QFETCH(QString, tidy);
        QCOMPARE(PathMap::tidy(raw), tidy);
    }

    void mapPaths()
    {
        using Rule = PathMap::Rule;
        const auto map = [](std::vector<Rule> rules, const char *path) { return PathMap(rules, "me.elf").local(path); };
        const Rule fw{"/home/dev/fw", "/here", {}};
        QCOMPARE(map({fw}, "/home/dev/fw/src/a.c"), "/here/src/a.c");
        QCOMPARE(map({fw}, "/home/dev/fw2/src/a.c"), "/home/dev/fw2/src/a.c"); // whole names only
        QCOMPARE(map({fw, {"/home/dev/fw/lib/", "/lib/", {}}}, "/home/dev/fw/lib/a.c"), "/lib/a.c"); // most specific
        QCOMPARE(map({fw, {"/home/dev/fw", "/mine", "me.elf"}}, "/home/dev/fw/a.c"), "/mine/a.c"); // for this program
        QCOMPARE(map({fw, {"/home/dev/fw", "/mine", "you.elf"}}, "/home/dev/fw/a.c"), "/here/a.c");
        QCOMPARE(map({{"/", "/image", {}}}, "/src/a.c"), "/image/src/a.c");
        QCOMPARE(map({{"\\\\server\\share", "/share", {}}}, "\\\\server\\share\\a.c"), "/share/a.c");
        QCOMPARE(map({{"C:\\", "/mnt/c", {}}}, "C:\\fw\\a.c"), "/mnt/c/fw/a.c");
        QCOMPARE(map({{"/home/dev", "~", {}}}, "/home/dev/a.c"), QDir::homePath() + "/a.c");
        QCOMPARE(map({{"", "/x", {}}, {"/home", "", {}}}, "/home/a.c"), "/home/a.c"); // incomplete
        // A less specific rule wins if only it leads to a file.
        const QString data = TEST_DATA;
        QCOMPARE(map({{"/b", data, {}}, {"/b/paths", "/gone", {}}}, "/b/paths/src/main.c"), data + "/paths/src/main.c");
#ifdef Q_OS_WIN // finds it under any name
        QCOMPARE(map({{"E:/b", data, {}}}, "e:\\B\\Paths\\SRC\\Main.C"), data + "/Paths/SRC/Main.C");
#else
        QCOMPARE(map({{"E:/b", data, {}}}, "e:\\B\\Paths\\SRC\\Main.C"), data + "/paths/src/main.c");
#endif
        // A file that is where the ELF says stays there if the rule leads nowhere.
        const QByteArray real = (data + "/kernel.c").toUtf8();
        QCOMPARE(map({{"/", "/gone", {}}}, real.constData()), QString(real));

        const auto learn = [](const char *a, const char *b) {
            const auto r = PathMap::learn(a, b);
            return r ? r->from + " > " + r->to : QString();
        };
        QCOMPARE(learn("/home/dev/fw/src/a.c", "/home/me/p/fw/src/a.c"), "/home/dev > /home/me/p");
        QCOMPARE(learn("C:\\p\\Src\\A.c", "/me/src/a.c"), "C:/p > /me");
        QCOMPARE(learn("src/a.c", "/me/src/a.c"), ". > /me");
        QCOMPARE(learn("/src/a.c", "/me/src/a.c"), "/ > /me");
        QCOMPARE(learn("/me/src/a.c", "/src/a.c"), "/me > /");
        QCOMPARE(learn("/src/a.c", "/src/a.c"), "");
        QCOMPARE(learn("/src/a.c", "/src/b.c"), "");
    }

    // Kernels that keep some of it in the control block.
    void savedInControlBlock()
    {
        using probe::SavedContext;
        struct Ram : probe::Memory {
            std::vector<uint32_t> words = std::vector<uint32_t>(128);
            std::vector<uint32_t> batch(std::span<const Op> ops) override
            {
                std::vector<uint32_t> r;
                for (const auto &op : ops)
                    r.push_back(words.at((op.address - 0x20000000) / 4));
                return r;
            }
            void repeat(std::span<const uint32_t>, const std::function<bool(std::span<const uint32_t>)> &, bool, Errands *) override { }
            void writeBytes(uint32_t, std::span<const uint8_t>) override { }
            void write32(uint32_t, uint32_t) override { }
            probe::Bytes readBytes(uint32_t a, uint32_t n) override
            {
                if (a < 0x20000000 || a + n > 0x20000000 + 4 * words.size())
                    throw std::runtime_error("no memory there");
                const auto *p = reinterpret_cast<const uint8_t *>(words.data()) + (a - 0x20000000);
                return probe::Bytes(p, p + n);
            }
        };
        for (const bool zephyr : {false, true})
            for (const bool fpu : {false, true}) {
                Ram ram;
                // The control block: the stack pointer, the return value, and for Zephyr R4-R11 and S16-S31.
                SavedContext c{zephyr ? SavedContext::Order::Zephyr : SavedContext::Order::Rtx, 0x20000000, 0x20000006, 0x20000010, 0x20000030};
                ram.words[0] = 0x20000100;
                ram.words[1] = (fpu ? 0xEDu : 0xFDu) << 16;
                size_t at = 64;
                const auto low = [&](size_t to) { for (uint32_t i = 0; i < 8; i++) ram.words[to + i] = 0x104 + i; };
                const auto high = [&](size_t to) { for (uint32_t i = 0; i < 16; i++) ram.words[to + i] = 0x210 + i; };
                if (zephyr) {
                    low(4);
                    high(12);
                } else {
                    if (fpu) {
                        high(at);
                        at += 16;
                    }
                    low(at);
                    at += 8;
                }
                for (const uint32_t v : {0x100u, 0x101u, 0x102u, 0x103u, 0x10Cu, 0x08000101u, 0x08000200u, 0x61000000u})
                    ram.words[at++] = v;
                for (uint32_t i = 0; fpu && i < 16; i++)
                    ram.words[at++] = 0x200 + i;
                if (fpu) {
                    ram.words[at] = 0x03000000;
                    at += 2;
                }
                const auto text = probe::toText(c);
                const auto back = probe::savedContextFrom(text);
                QVERIFY(back && probe::toText(*back) == text && back->order == c.order);
                auto saved = readSavedRegisters(ram, *back);
                QVERIFY(saved);
                for (uint8_t i = 0; i < 13; i++)
                    QCOMPARE((*saved)[i], 0x100u + i);
                QCOMPARE((*saved)[13], uint32_t(0x20000000 + 4 * at));
                QCOMPARE((*saved)[15], 0x08000200u);
                for (uint8_t i = 0; fpu && i < 32; i++)
                    QCOMPARE((*saved)[uint8_t(64 + i)], 0x200u + i);
                QCOMPARE((*saved).contains(33), fpu);
            }
        { // a RISC-V core's, by ESP-IDF
            Ram ram;
            const SavedContext c{SavedContext::Order::Espressif, 0x20000000};
            const auto back = probe::savedContextFrom(probe::toText(c));
            QVERIFY(back && back->order == c.order && back->pointer == c.pointer);
            ram.words[0] = 0x20000010;
            ram.words[4] = 0x42001234;
            for (uint32_t i = 1; i < 32; i++)
                ram.words[4 + i] = 0x100 + i;
            ram.words[4 + 2] = 0x20000090;
            auto saved = readSavedRegisters(ram, *back);
            QVERIFY(saved && (*saved)[probe::RunControl::kRiscvPc] == 0x42001234 && (*saved)[1] == 0x101 && (*saved)[31] == 0x11F && (*saved)[2] == 0x20000090 && !saved->contains(3));
            ram.words[4 + 2] = 0; // not there
            saved = readSavedRegisters(ram, *back);
            QVERIFY(saved && (*saved)[2] == 0x20000090);
            ram.words[4] = 0x60000000; // no code
            QVERIFY(!readSavedRegisters(ram, *back));
        }
        for (const int status : {29, 30, 1}) { // by FreeRTOS's own port, up to V10.4, V11.2, and since
            Ram ram;
            const auto back = probe::savedContextFrom(probe::toText(SavedContext{SavedContext::Order::Riscv, 0x20000000}));
            QVERIFY(back && back->order == SavedContext::Order::Riscv);
            ram.words[0] = 0x20000010;
            uint32_t *const w = &ram.words[4];
            w[0] = 0x10001234;
            uint32_t *next = w + (status == 1 ? 2 : 1);
            *next++ = 0x101;
            for (uint32_t i = 5; i < 32; i++)
                *next++ = 0x100 + i;
            w[30] = status == 29 ? 0x20001000 : 0; // another stack frame, or the depth
            w[status] = 0x1880;
            auto saved = readSavedRegisters(ram, *back);
            QVERIFY(saved && (*saved)[probe::RunControl::kRiscvPc] == 0x10001234 && (*saved)[1] == 0x101 && (*saved)[5] == 0x105 && (*saved)[31] == 0x11F);
            QCOMPARE((*saved)[2], status == 29 ? 0x20000088u : 0x2000008Cu);
            QVERIFY(!saved->contains(3) && !saved->contains(4));
            w[status] = 0x20000040; // no status
            QVERIFY(!readSavedRegisters(ram, *back));
        }
        { // where a RISC-V instruction reads or writes, as encoded by the assembler
            std::vector<uint32_t> x(32);
            for (uint32_t i = 1; i < 32; i++)
                x[i] = 0x1000 * i;
            const std::pair<uint32_t, uint32_t> cases[] = {{0xffc5a503u, 0xaffcu}, {0xfcae2e23u, 0x1bfdcu}, {0x7ff94503u, 0x127ffu}, {0x80a89023u, 0x10800u}, {0x42e8u, 0xd044u}, {0xdc68u, 0x807cu}, {0x557eu, 0x20fcu}, {0xc5aau, 0x20c8u}, {0x81e8u, 0xb003u}, {0x85e8u, 0xb002u}, {0x8bc8u, 0xf001u}, {0x8fa8u, 0xf002u}, {0x00b6252fu, 0xc000u}, {0x1009a52fu, 0x13000u}};
            for (const auto &[code, address] : cases)
                QCOMPARE(probe::riscvAccess(code, x).value_or(1), address);
            for (const uint32_t code : {0x00b50533u, 0x0001u, 0x8082u, 0x952eu}) // add, nop, ret, and a short add
                QVERIFY(!probe::riscvAccess(code, x));
        }
        const auto plain = probe::savedContextFrom("0x20000040");
        QVERIFY(plain && plain->pointer == 0x20000040 && plain->order == SavedContext::Order::Stack);
        for (const char *bad : {"", "x", "20000000 rtx", "20000000 other 1", "20000000 zephyr 1 2", "20000000 rtx 1 2"})
            QVERIFY(!probe::savedContextFrom(bad));
    }

    void savedRegisters_data()
    {
        QTest::addColumn<QList<int>>("head"); // -1: PSPLIM and such, -2: EXC_RETURN, -3: S16-S31, else the register
        QTest::addColumn<uint>("ret");
        const QList<int> r = {4, 5, 6, 7, 8, 9, 10, 11};
        QTest::newRow("M3") << r << 0u;
        QTest::newRow("M4F") << r + QList<int>{-2} << 0xFFFFFFFDu;
        QTest::newRow("M4F with FPU") << r + QList<int>{-2} << 0xFFFFFFEDu;
        QTest::newRow("M0 since V11") << QList<int>{-2} + r << 0xFFFFFFFDu;
        QTest::newRow("ThreadX with FPU") << QList<int>{-2, -3} + r << 0xFFFFFFEDu;
        QTest::newRow("M33") << QList<int>{-1, -2} + r << 0xFFFFFFBCu;
        QTest::newRow("M33 with FPU") << QList<int>{-1, -2} + r << 0xFFFFFFACu;
        QTest::newRow("M33 with TrustZone") << QList<int>{-1, -1, -2} + r << 0xFFFFFFBCu;
        QTest::newRow("M85") << QList<int>{-1, -1, -1, -1, -1, -2} + r << 0xFFFFFFACu;
        QTest::newRow("M85 with TrustZone") << QList<int>{-1, -1, -1, -1, -1, -1, -2} + r << 0xFFFFFFBCu;
    }
    void savedRegisters()
    {
        QFETCH(QList<int>, head);
        QFETCH(uint, ret);
        struct Ram : probe::Memory {
            uint32_t base = 0x20000000;
            std::vector<uint32_t> words;
            std::vector<uint32_t> batch(std::span<const Op>) override { return {}; }
            void repeat(std::span<const uint32_t>, const std::function<bool(std::span<const uint32_t>)> &, bool, Errands *) override { }
            void writeBytes(uint32_t, std::span<const uint8_t>) override { }
            void write32(uint32_t, uint32_t) override { }
            probe::Bytes readBytes(uint32_t a, uint32_t n) override
            {
                if (a < base || a + n > base + 4 * words.size())
                    throw std::runtime_error("no memory there");
                const auto *p = reinterpret_cast<const uint8_t *>(words.data()) + (a - base);
                return probe::Bytes(p, p + n);
            }
        };
        for (const bool aligned : {false, true}) {
            Ram ram;
            const auto high = [&] {
                for (uint32_t i = 16; i < 32; i++)
                    ram.words.push_back(0x200 + i);
            };
            for (const int h : head)
                if (h == -3)
                    high();
                else
                    ram.words.push_back(h == -1 ? 0x20000100u : h == -2 ? ret : 0x100u + uint32_t(h));
            const bool fpu = ret && !(ret & 0x10);
            if (fpu && !head.contains(-3))
                high();
            for (const uint32_t i : {0, 1, 2, 3, 12})
                ram.words.push_back(0x100 + i);
            ram.words.insert(ram.words.end(), {0x08000101, 0x08000200, 0x61000000u | uint32_t(aligned) << 9 | uint32_t(fpu) << 20});
            for (uint32_t i = 0; fpu && i < 16; i++)
                ram.words.push_back(0x200 + i);
            if (fpu)
                ram.words.insert(ram.words.end(), {0x03000000, 0});
            const uint32_t end = ram.base + uint32_t(4 * ram.words.size()) + (aligned ? 4 : 0);
            ram.words.insert(ram.words.end(), 8, 0); // the caller's
            const auto saved = readSavedRegisters(ram, ram.base);
            QVERIFY(saved);
            auto r = *saved;
            for (uint8_t i = 0; i < 13; i++)
                QCOMPARE(r[i], 0x100u + i);
            QCOMPARE(r[13], end);
            QCOMPARE(r[14], 0x08000101u);
            QCOMPARE(r[15], 0x08000200u);
            for (uint8_t i = 0; fpu && i < 32; i++)
                QCOMPARE(r[uint8_t(64 + i)], 0x200u + i);
            QCOMPARE(r[33], fpu ? 0x03000000u : 0u);
        }
        Ram junk;
        junk.words.assign(64, 0xA5A5A5A5);
        QVERIFY(!readSavedRegisters(junk, junk.base));
        QVERIFY(!readSavedRegisters(junk, junk.base + 2));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, readSavedRegisters(junk, 0));
    }

    void readPacks()
    {
        const QString pack = TEST_DATA "/pack/Made.Up.pack";
        const auto chips = chipsIn(pack);
        QStringList names;
        for (const auto &c : chips)
            names << c.name + "/" + c.vendor;
        QCOMPARE(names, QStringList({"UP100/Made", "UP200A/Made", "UP200B/Made", "UP300/Made", "UP400/Made"}));
        const auto all = flashAlgorithms(chips[0]);
        QCOMPARE(all.size(), 1u); // not the one that is no default
        const auto &a = all[0];
        QCOMPARE(a.name, "Made-up flash");
        QCOMPARE(a.start, 0x08000000u);
        QCOMPARE(a.size, 0x20000u);
        QCOMPARE(a.pageSize, 256u);
        QCOMPARE(a.eraseMs, 500u);
        QCOMPARE(a.sectors.size(), 2u);
        QVERIFY(a.sectors[1].offset == 0x4000 && a.sectors[1].size == 0x4000);
        QCOMPARE(a.ramStart, 0x20000000u);
        QCOMPARE(a.ramSize, 0x8000u); // all there is, rather than what the pack sets aside
        QVERIFY(a.code.size() > a.staticBase && a.code[a.staticBase] == 7);
        // One defined by the chip, for its variant, without RAM of its own.
        const auto variant = flashAlgorithms(chips[1]);
        QCOMPARE(variant[0].size, 0x10000u);
        QCOMPARE(variant[0].ramStart, 0x20000000u);
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, flashAlgorithms(chips[3]));
        // Too little until the end of the RAM, so it starts lower, as on the RP2040.
        const auto low = flashAlgorithms(chips[4])[0];
        QVERIFY(low.ramSize >= low.ramNeeded() && low.ramStart < 0x20007C00 && low.ramStart % 8 == 0 && low.ramStart + low.ramSize == 0x20008000);
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, chipsIn(TEST_DATA "/kernel.elf"));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, chipsIn("/nowhere.pack"));
        const probe::Bytes junk(100, 1);
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, probe::readFlashAlgorithm(junk));
        QVERIFY(!a.map);
        // Our own, for a chip without a pack.
        const auto own = chipsIn(findPacks().at(0));
        QCOMPARE(own.size(), 1u);
        QCOMPARE(own[0].name, "RP2350");
        const auto rp = flashAlgorithms(own[0]);
        QCOMPARE(rp.size(), 2u); // for each kind of cores
        QVERIFY(!rp[0].riscv && rp[1].riscv);
        for (const auto &r : rp) {
            QCOMPARE(r.start, 0x10000000u);
            QCOMPARE(r.size, 0x1000000u);
            QCOMPARE(r.ramStart, 0x20000000u);
            QCOMPARE(r.ramSize, 0x10000u); // never more than that
            QVERIFY(r.map && *r.map < r.code.size());
            QVERIFY(r.sectors.size() == 1 && r.sectors[0].size == 0x1000);
        }
    }

    void findsDefinitions_data()
    {
        QTest::addColumn<QString>("elf");
        QTest::newRow("DWARF 4") << TEST_DATA "/definitions/dwarf4.elf";
        QTest::newRow("DWARF 5") << TEST_DATA "/definitions/dwarf5.elf";
    }
    void findsDefinitions()
    {
        QFETCH(const QString, elf);
        // Places are marked in the source.
        const auto placeOf = [](const QString &mark) {
            for (const char *name : {"one.c", "two.cpp", "shared.h"}) {
                QFile f(QStringLiteral(TEST_DATA "/definitions/") + name);
                if (!f.open(QIODevice::ReadOnly))
                    return QString();
                const auto lines = QString::fromUtf8(f.readAll()).split('\n');
                for (int i = 0; i < lines.size(); i++)
                    if (lines[i].endsWith("// " + mark))
                        return QStringLiteral("%1:%2").arg(name).arg(i + 1);
            }
            return QString();
        };
        const auto look = [&](const QString &expression, const QString &from) {
            const QString place = placeOf("U " + from);
            QStringList all;
            for (const auto &d : probe::findDefinitions(elf.toStdString(), expression.toStdString(), place.section(':', 1).toInt(),
                                                        [&](const std::string &f) { return PathMap::tidy(QString::fromStdString(f)) == "/src/" + place.section(':', 0, 0); }))
                all << QStringLiteral("%1:%2").arg(PathMap::fileName(QString::fromStdString(d.file))).arg(d.line) + (d.declared ? "?" : "");
            all.sort();
            return all.join(' ');
        };
        const struct { const char *expression, *from, *to; } cases[] = {
            {"count", "helper", "count in helper"}, // a local hides the global
            {"count", "inner", "count"},            // but not in the next function
            {"calls", "helper", "calls"},
            {"same", "helper", "same in one.c"},    // static in two files
            {"same", "helper two", "same in two.cpp"},
            {"helper", "inner", "helper in one.c"},
            {"helper", "shared", "helper in two.cpp"},
            {"n", "inner", "inner n"},
            {"motor", "second", "motor in second"},
            {"second", "before", "motor in second"},  // the same line. In the header is only a prototype
            {"sum", "second", "sum"},
            {"motor->next->gains", "second", "motor.gains"},
            {"motor->next->gains[1].kp", "second", "gains_t"},
            {"motor->speed", "second", "motor.speed"}, // in an anonymous union
            {"g_motor.count", "start", "motor.count"}, // not one of the other three
            {"g_motor", "start", "g_motor"},
            {"MODE_ON", "end of second", "MODE_ON"},
            {"shared_function", "start", "shared_function"}, // not where it is declared
            {"g_hidden", "start", "g_hidden"},
            {"g_hidden->secret", "start", "hidden.secret"}, // this file only knows that the struct exists
            {"m_state", "step", "m_state"},
            {"this->m_state", "step", "m_state"},
            {"app::g_filter", "shared", "g_filter"},
            {"app::g_filter.step", "shared", "step"},
            {"g_filter.inherited", "shared", "inherited"},
            {"gains_t", "second", "gains_t"},
        };
        for (const auto &c : cases)
            if (c.to) {
                QVERIFY2(!placeOf(QString("D ") + c.to).isEmpty(), c.to);
                QVERIFY2(look(c.expression, c.from) == placeOf(QString("D ") + c.to),
                         qPrintable(QStringLiteral("%1 from %2: %3, not %4").arg(c.expression, c.from, look(c.expression, c.from), placeOf(QString("D ") + c.to))));
            }
        // Several with nothing to tell them apart.
        QCOMPARE(look("helper", "nowhere"), placeOf("D helper in one.c") + " " + placeOf("D helper in two.cpp"));
        for (const char *none : {"", "nothing", "1x", "a b", "a +", "a[", "a.", "g_motor->", "(int)x"})
            QCOMPARE(look(none, "second"), "");
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, probe::findDefinitions("/nowhere", "a", 1, [](const auto &) { return true; }));
        QVERIFY(probe::findDefinitions(TEST_DATA "/pack/kinds.zip", "a", 1, [](const auto &) { return true; }).empty());
    }

    void tellsProgramsApart()
    {
        using probe::Program;
        Program boot, app, other, inRam;
        boot.segments = {{0x10000000, 0x400, false}, {0x20000000, 0x100, true}};
        app.segments = {{0x10010000, 0x1000, false}, {0x20000000, 0x800, true}};
        other.segments = {{0x10010000, 0x800, false}, {0x20000000, 0x900, true}};
        inRam.segments = {{0x20000200, 0x100, false}};
        const Program *all[] = {&boot, &app, &other, &inRam};
        using List = std::vector<size_t>;
        QCOMPARE(probe::programsAt(all, 0x10000000), List{0});
        QCOMPARE(probe::programsAt(all, 0x100003FF), List{0});
        QCOMPARE(probe::programsAt(all, 0x10000400), List{});
        QCOMPARE(probe::programsAt(all, 0x10010010), (List{1, 2}));
        QCOMPARE(probe::programsAt(all, 0x10010900), List{1});
        QCOMPARE(probe::programsAt(all, 0x20000210), List{3}); // code goes before data
        QCOMPARE(probe::programsAt(all, 0x20000010), (List{0, 1, 2}));
        QCOMPARE(probe::programsAt({}, 0), List{});
        QVERIFY(probe::overlap(app, other) && probe::overlap(other, app) && !probe::overlap(boot, app));

        // Pieces of a real one, and memory that has them, or not quite.
        FakeChip chip;
        chip.a.start = 0x08000000;
        const std::string elf = TEST_DATA "/definitions/dwarf5.elf";
        const auto pieces = probe::piecesOf(elf, 0x10040);
        QVERIFY(!pieces.empty() && pieces[0].address == 0x10000);
        QVERIFY(std::any_of(pieces.begin(), pieces.end(), [](const auto &p) { return p.address <= 0x10040 && 0x10040 < p.address + p.data.size(); }));
        QVERIFY(!probe::holds(chip, pieces)); // there is no memory at that address
        auto moved = pieces;
        for (auto &p : moved)
            p.address += 0x08000000 - 0x10000;
        QVERIFY(!probe::holds(chip, moved));
        for (const auto &p : moved)
            std::copy(p.data.begin(), p.data.end(), chip.flash.begin() + (p.address - 0x08000000));
        QVERIFY(probe::holds(chip, moved));
        chip.flash[moved.back().address - 0x08000000] ^= 1;
        QVERIFY(!probe::holds(chip, moved));
        QVERIFY(!probe::holds(chip, {}));
        QVERIFY(probe::piecesOf("/nowhere", 0).empty() && probe::piecesOf(TEST_DATA "/pack/kinds.zip", 0).empty());
    }

    void readZipFiles()
    {
        // Made by Python: stored, deflated, in a folder, empty, with a comment at the end.
        const QString path = TEST_DATA "/pack/kinds.zip";
        const ZipFile zip(path);
        QCOMPARE(zip.names().size(), 4);
        QCOMPARE(zip.read("stored.txt"), "stored");
        QCOMPARE(zip.read("empty"), "");
        QCOMPARE(zip.read("a/b/large.txt"), QByteArray("0123456789").repeated(10'000));
        QCOMPARE(zip.read("back/slash.txt"), "slash");
        QVERIFY(!zip.contains("large.txt"));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, zip.read("nothing"));

        // Damaged in any place, it gives an error or the right contents, never anything else.
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray good = file.readAll();
        QTemporaryDir temp;
        int errors = 0;
        const auto attempt = [&](const QByteArray &data) {
            QFile f(temp.path() + "/bad.zip");
            if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size())
                return false;
            f.close();
            try {
                const ZipFile bad(f.fileName());
                for (const QString &name : bad.names())
                    try {
                        const QByteArray all = bad.read(name);
                        if (zip.contains(name) && all != zip.read(name))
                            return false;
                    } catch (const std::runtime_error &) {
                        errors++;
                    }
            } catch (const std::runtime_error &) {
                errors++;
            }
            return true;
        };
        for (qsizetype i = 0; i < good.size(); i++) {
            QVERIFY2(attempt(good.left(i)), qPrintable(QString::number(i)));
            for (const int change : {0x01, 0x80, 0xFF}) {
                QByteArray data = good;
                data[i] = char(data[i] ^ change);
                QVERIFY2(attempt(data), qPrintable(QString::number(i)));
            }
        }
        QVERIFY(errors > good.size());
    }

    void programFlash()
    {
        using namespace probe;
        FakeChip chip;
        chip.a = flashAlgorithms(chipsIn(TEST_DATA "/pack/Made.Up.pack")[0])[0];
        const std::vector<FlashAlgorithm> algorithms = {chip.a};
        // Something is there already, and must stay except where the program goes.
        for (size_t i = 0; i < chip.flash.size(); i++)
            chip.flash[i] = uint8_t(i * 7);
        auto expected = chip.flash;
        ProgramImage image;
        image.entry = 0x08000100;
        image.main = 0x08000200;
        const auto add = [&](uint32_t address, size_t size, uint8_t seed) {
            Bytes b(size);
            for (size_t i = 0; i < size; i++)
                b[i] = uint8_t(seed + i * 3);
            std::copy(b.begin(), b.end(), expected.begin() + (address - 0x08000000));
            image.segments.push_back({address, b});
        };
        add(0x08000000, 0x1234, 1);  // two small sectors
        add(0x08003FF0, 0x20, 5);    // over the change of sector size
        add(0x0801FFFF, 1, 9);       // the last byte
        ProgramProgress progress;
        auto result = programTarget(chip, chip, algorithms, image, AfterProgram::StopAtMain, progress);
        QVERIFY(chip.flash == expected);
        QCOMPARE(result.bytes, 0x1234u + 0x20 + 1);
        QCOMPARE(result.sectors, 5u);
        QCOMPARE(result.written, 5u);
        QCOMPARE(std::count(chip.calls.begin(), chip.calls.end(), "erase"), 5);
        QCOMPARE(chip.calls.front(), "init1");
        QCOMPARE(chip.calls.back(), "finish2");
        QVERIFY(chip.halted && chip.r[15] == image.main && chip.breakpoints.empty());
        QCOMPARE(progress.done.load(), result.bytes);

        // Again: nothing to do. With one byte changed: one sector.
        chip.calls.clear();
        result = programTarget(chip, chip, algorithms, image, AfterProgram::Run, progress);
        QVERIFY(chip.calls.empty() && result.written == 0 && !chip.halted);
        image.segments[0].data[0x1100] ^= 1;
        expected[0x1100] ^= 1;
        result = programTarget(chip, chip, algorithms, image, AfterProgram::Run, progress);
        QVERIFY(chip.flash == expected && result.written == 1);

        const auto why = [&](const ProgramImage &i) {
            try {
                programTarget(chip, chip, algorithms, i, AfterProgram::Run, progress);
            } catch (const std::exception &e) {
                return QString(e.what());
            }
            return QString();
        };
        // Nothing is touched if part of it does not fit.
        auto wrong = image;
        wrong.segments.push_back({0x0801FFF0, Bytes(0x20)});
        const auto before = chip.flash;
        const int resets = chip.resetCount;
        QVERIFY(why(wrong).contains("0x0801fff0"));
        QVERIFY(chip.flash == before && chip.resetCount == resets);
        // A server that takes the program and does nothing with it: then our own routines do it.
        struct Useless final : FlashServer {
            int written = 0;
            std::vector<Region> flashRegions() override { return {}; }
            void resetByServer() override { }
            void eraseFlash(uint32_t, uint32_t) override { }
            void writeFlash(uint32_t, std::span<const uint8_t> data, const std::function<void(size_t)> &) override { written += int(data.size()); }
            void finishFlash() override { }
            bool takesPlainWrites() const override { return true; }
        } useless;
        chip.server = &useless;
        image.segments[0].data[5] ^= 1;
        expected[5] ^= 1;
        QCOMPARE(programTarget(chip, chip, algorithms, image, AfterProgram::Run, progress).written, 1u);
        QVERIFY(useless.written > 0 && chip.flash == expected);
        chip.server = nullptr;
        const auto after = chip.flash;
        // RAM that is not what it should be. Again nothing is touched.
        image.segments[0].data[0] ^= 1;
        std::fill(chip.ram.begin(), chip.ram.end(), 0);
        chip.deaf = true;
        const QString deaf = why(image);
        qInfo("%s", qPrintable(deaf));
        QVERIFY(deaf.contains("the RAM at 0x20000000 does not hold") && deaf.contains("it has 0x00000000, not 0xbe00be00") && deaf.contains("changed nothing"));
        chip.deaf = false;
        chip.restless = true;
        QVERIFY(why(image).contains("changes by itself"));
        chip.restless = false;
        QVERIFY(chip.flash == after);
        // Errors of the routines.
        chip.failAt = 0x08000000;
        // Both preparing and erasing get that address, so either may be blamed.
        QVERIFY(why(image).contains("error 1"));
        chip.failAt = 0;
        image.segments[1].data[0] ^= 1;
        chip.hangAt = 0x08003000;
        QVERIFY(why(image).contains("erase the flash at 0x08003000: it takes too long"));
        QVERIFY(chip.halted);
        chip.hangAt = 0;
        progress.cancel = true;
        QVERIFY(why(image).contains("cancelled"));
        progress.cancel = false;
        QCOMPARE(why(image), QString());
        QVERIFY(std::equal(image.segments[0].data.begin(), image.segments[0].data.end(), chip.flash.begin()));

        // Entirely in RAM: no flash routines needed.
        ProgramImage ram;
        ram.entry = 0x20001100;
        ram.segments.push_back({0x20001000, {0x00, 0x40, 0x00, 0x20, 0x01, 0x11, 0x00, 0x20}});
        chip.calls.clear();
        QCOMPARE(programTarget(chip, chip, {}, ram, AfterProgram::Run, progress).sectors, 0u);
        QVERIFY(chip.calls.empty() && chip.vtor == 0x20001000 && chip.r[13] == 0x20004000 && chip.r[15] == 0x20001100);
        QVERIFY(programError([&] { programTarget(chip, chip, {}, image, AfterProgram::Run, progress); }).contains("no flash"));
    }
    static QString programError(const std::function<void()> &f)
    {
        try {
            f();
        } catch (const std::exception &e) {
            return e.what();
        }
        return {};
    }

    void taskLoadOfGapsAndUnknowns()
    {
        History h(4096);
        QVERIFY(taskLoad(h, 0, 1).empty());
        const Variable v{"pxCurrentTCB", 0, Type::U32};
        h.setVariables({v});
        QVERIFY(taskLoad(h, 0, 1).empty());
        // A quarter of the time for one, then a long halt, then samples without the variable.
        double t = 0;
        for (int i = 0; i < 1000; i++, t += 1e-3)
            h.append({v}, std::vector<double>{t, i % 4 ? 0x20001000p0 : 0x20002000p0});
        t += 5;
        for (int i = 0; i < 1000; i++, t += 1e-3)
            h.append({v}, std::vector<double>{t, i % 4 ? 0x20001000p0 : 0x20002000p0});
        for (int i = 0; i < 500; i++, t += 1e-3)
            h.append({}, std::vector<double>{t});
        const auto load = taskLoad(h, 0, t);
        QCOMPARE(load.size(), 2u);
        QVERIFY(std::abs(load.at(0x20002000) - 0.25) < 0.002);
        QVERIFY(std::abs(load.at(0x20001000) + load.at(0x20002000) - 1) < 1e-9);
        QVERIFY(taskLoad(h, 2, 3).empty()); // inside the halt
        QVERIFY(taskLoad(h, 3, 2).empty()); // backwards
        // Two cores: the first is idle half of the time, the other always.
        const Variable w{"pxCurrentTCBs[1]", 4, Type::U32};
        History two(4096);
        two.setVariables({v, w});
        for (int i = 0; i < 1000; i++)
            two.append({v, w}, std::vector<double>{i * 1e-3, i % 2 ? 0x20001000p0 : 0x20002000p0, 0x20003000p0});
        const auto both = taskLoad(two, 0, 1);
        QVERIFY(both.size() == 3 && std::abs(both.at(0x20003000) - 0.5) < 1e-9 && std::abs(both.at(0x20001000) - 0.25) < 0.002);
        // A full history, as for a frozen minute.
        History big;
        big.setVariables({v});
        std::vector<double> rows;
        for (int i = 0; i < 1 << 20; i++)
            rows.insert(rows.end(), {i * 6e-5, double(0x20000000 + i % 7 * 256)});
        big.append({v}, rows);
        QElapsedTimer timer;
        timer.start();
        QCOMPARE(taskLoad(big, 0, 100).size(), 7u);
        qInfo("load of 1M samples: %lld ms", timer.elapsed());
        // Interrupts take the place of the task. Other bits of the register say nothing about that.
        const Variable x{"x", 4}, icsr{"icsr", 0xE000ED04};
        const double nan = std::nan(""), task = 0x20001000;
        const std::vector<double> before{0, 5, 0, task, 1, 5, 0x0040F80F, task, 2, 5, 0x0040F800, task, 3, 5, nan, task, 4, 5, 16, nan};
        auto marked = before;
        markInterrupts({x, icsr, v}, marked, v, icsr);
        QCOMPARE(marked[3], task);
        QCOMPARE(marked[7], 15.0);
        QVERIFY(std::abs(interruptLoad({{0, 0.1}, {15, 0.25}, {0x1FF, 0.5}, {0x20001000, 0.15}}) - 0.75) < 1e-9);
        QCOMPARE(marked[11], task);
        QCOMPARE(marked[15], task);
        QVERIFY(std::isnan(marked[19]) && marked[6] == before[6]);
        marked = before;
        markInterrupts({x, {"other", 8}, v}, marked, v, icsr);
        QVERIFY(marked[7] == task);
    }

    void measuring()
    {
        const Variable x{"x", 0, Type::F32};
        History h(1024);
        h.setVariables({x});
        const double gap = std::nan("");
        const auto add = [&](double t, std::initializer_list<double> all) {
            std::vector<double> rows;
            for (const double y : all)
                rows.insert(rows.end(), {t++, y});
            h.append({x}, rows);
        };
        add(0, {3, -4, gap, 5, 100});
        auto s = statistics(h, 0, 0, 3);
        QVERIFY(s.samples == 3 && s.least == -4 && s.most == 5);
        QVERIFY(std::abs(s.mean - 4. / 3) < 1e-12 && std::abs(s.rms - std::sqrt(50. / 3)) < 1e-12);
        QCOMPARE(statistics(h, 0, 1.5, 2.5).samples, uint64_t(0));
        QCOMPARE(statistics(h, 0, 5, 9).samples, uint64_t(0));
        QVERIFY(valueAt(h, 0, 1) == -4 && valueAt(h, 0, 3.9) == 5 && valueAt(h, 0, 99) == 100);
        QVERIFY(std::isnan(valueAt(h, 0, -1)) && std::isnan(valueAt(h, 0, 2.5)));

        const auto run = [&](Trigger::Edge edge, bool repeat, std::initializer_list<double> all) {
            h.clear();
            add(0, {50}); // from before
            Trigger t({x, edge, 10, repeat});
            std::vector<double> found;
            t.look(h, 0, 2);
            for (const double y : all) {
                add(h.time(h.end() - 1) + 1, {y});
                if (const auto at = t.look(h, 0, 2))
                    found.push_back(*at);
            }
            return found;
        };
        using E = Trigger::Edge;
        using V = std::vector<double>;
        QCOMPARE(run(E::Rising, false, {20, 5, 10, 11, 12, 5, 20, 20, 20}), V{3}); // to the level is enough
        QCOMPARE(run(E::Falling, false, {20, 5, 10, 11, 12, 5, 20, 20, 20}), V{2});
        QCOMPARE(run(E::Either, false, {5, 5, 11, 12, 5}), V{3});
        QVERIFY(run(E::Rising, false, {5, gap, 20, 20, 20, 20}).empty()); // nobody knows when
        QVERIFY(run(E::Rising, false, {5, 5, 20, 20}).empty()); // not enough after it yet
        QVERIFY(run(E::Rising, false, {10, 11, 10, 12, 12, 12}).empty());
        QCOMPARE(run(E::Rising, true, {5, 20, 5, 20, 5, 20, 5, 5, 5}), (V{2, 6})); // skips what comes while it waits
        // Cleared, and armed again.
        h.clear();
        Trigger t({x, E::Rising, 10, false});
        add(0, {5, 5, 5});
        t.look(h, 0, 0);
        h.clear();
        add(0, {5, 20});
        QCOMPARE(t.look(h, 0, 0).value_or(-1), 1.0);
        add(2, {5, 20});
        QVERIFY(!t.look(h, 0, 0) && !t.armed());
        t.arm();
        QVERIFY(!t.look(h, 0, 0));
        add(4, {5, 20});
        QCOMPARE(t.look(h, 0, 0).value_or(-1), 5.0);
    }

    void historyWraps()
    {
        History h(8);
        const Variable a{"a", 0, Type::U32};
        h.setVariables({a});
        for (int i = 0; i < 20; i++)
            h.append({a}, std::vector<double>{i * 0.1, double(i)});
        QCOMPARE(h.begin(), uint64_t(12));
        QCOMPARE(h.end(), uint64_t(20));
        QCOMPARE(h.value(0, 12), 12.0);
        QCOMPARE(h.find(1.55), uint64_t(16));
        QCOMPARE(h.find(0), uint64_t(12));
        QCOMPARE(h.find(99), uint64_t(20));
        h.clear();
        QVERIFY(h.empty());
    }

    void historyKeepsColumnsWhenSelectionChanges()
    {
        History h(8);
        const Variable a{"a", 0, Type::U32}, b{"b", 4, Type::U32};
        h.setVariables({a});
        h.append({a}, std::vector<double>{0, 10});
        h.setVariables({b, a});
        QVERIFY(std::isnan(h.value(0, 0)));
        QCOMPARE(h.value(1, 0), 10.0);
        h.append({a}, std::vector<double>{1, 11}); // was still on its way when b was added
        QVERIFY(std::isnan(h.value(0, 1)));
        QCOMPARE(h.value(1, 1), 11.0);
        h.append({b, a}, std::vector<double>{2, 20, 12});
        QCOMPARE(h.value(0, 2), 20.0);
        QCOMPARE(h.value(1, 2), 12.0);
    }

    void rttText()
    {
        FakeChip chip;
        struct Writable final : probe::Memory { // the fake chip reads one word at a time, and refuses writes by word
            FakeChip &c;
            explicit Writable(FakeChip &chip) : c(chip) { }
            std::vector<uint32_t> batch(std::span<const Op> ops) override
            {
                std::vector<uint32_t> all;
                for (const Op &op : ops) {
                    const auto b = c.readBytes(op.address, 4 * op.words);
                    all.resize(all.size() + op.words);
                    std::memcpy(&all[all.size() - op.words], b.data(), b.size());
                }
                return all;
            }
            void repeat(std::span<const uint32_t>, const std::function<bool(std::span<const uint32_t>)> &, bool, Errands *) override { }
            probe::Bytes readBytes(uint32_t a, uint32_t n) override { return c.readBytes(a, n); }
            void writeBytes(uint32_t a, std::span<const uint8_t> d) override { c.writeBytes(a, d); }
            void write32(uint32_t a, uint32_t v) override { c.writeBytes(a, {reinterpret_cast<const uint8_t *>(&v), 4}); }
        } memory(chip);
        const uint32_t block = 0x20000100, up = 0x20001000, down = 0x20002000, name = 0x20000300;
        QVERIFY(!probe::readRtt(memory, block));
        const auto put = [&](uint32_t at, uint32_t v) {
            for (int i = 0; i < 4; i++)
                chip.ram[at - 0x20000000 + uint32_t(i)] = uint8_t(v >> (8 * i));
        };
        const auto get = [&](uint32_t at) { return probe::Memory::Op{at}; };
        std::memcpy(&chip.ram[0x100], "SEGGER RTT", 10);
        std::memcpy(&chip.ram[0x300], "Terminal", 8);
        put(block + 16, 2), put(block + 20, 1);
        for (const auto &[i, d, size] : {std::tuple(0u, up, 16u), {2u, down, 8u}}) {
            put(block + 24 + 24 * i, name);
            put(block + 28 + 24 * i, d);
            put(block + 32 + 24 * i, size);
        }
        const auto channels = probe::readRtt(memory, block);
        QVERIFY(channels && channels->up.size() == 2 && channels->down.size() == 1);
        const auto &out = channels->up[0], &in = channels->down[0];
        QCOMPARE(out.name, "Terminal");
        QVERIFY(out.size == 16 && channels->up[1].size == 0 && in.data == down);
        QVERIFY(probe::rttTake(memory, out).empty());

        // Around the end of the ring.
        std::memcpy(&chip.ram[0x1000], "world!..Hello, x", 16);
        put(out.written(), 6), put(out.written() + 4, 8);
        const auto text = probe::rttTake(memory, out);
        QCOMPARE(std::string(text.begin(), text.end()), "Hello, xworld!");
        const auto op = get(out.written() + 4);
        QCOMPARE(memory.batch({&op, 1})[0], 6u);
        QVERIFY(probe::rttTake(memory, out).empty());
        // Input: 7 of 8 bytes fit, then nothing until the firmware reads.
        const std::string say = "0123456789";
        const std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t *>(say.data()), say.size());
        put(in.written(), 5), put(in.written() + 4, 5);
        QCOMPARE(probe::rttPut(memory, in, bytes), size_t(7));
        QCOMPARE(probe::rttPut(memory, in, bytes.subspan(7)), size_t(0));
        QCOMPARE(std::string(&chip.ram[0x2000], &chip.ram[0x2008]).substr(0, 4), "3456");
        QCOMPARE(std::string(&chip.ram[0x2005], &chip.ram[0x2008]), "012");
        put(out.written(), 16);
        QVERIFY_THROWS_EXCEPTION(probe::RttChanged, probe::rttTake(memory, out));

        // Control codes, cut in two at any place.
        const std::string raw = "a\x1b[1;32mgreen\x1b[0m\r\n\xFF\x31" "b\x1b" "c\td";
        for (size_t cut = 0; cut <= raw.size(); cut++) {
            probe::RttFilter filter;
            std::string all;
            for (const auto &part : {raw.substr(0, cut), raw.substr(cut)}) {
                const auto r = filter.feed({reinterpret_cast<const uint8_t *>(part.data()), part.size()});
                all.append(r.text.begin(), r.text.end());
            }
            QCOMPARE(all, "agreen\nb\td");
        }
        probe::RttFilter filter;
        const std::string wipe = "old\x1b[2Jnew";
        const auto r = filter.feed({reinterpret_cast<const uint8_t *>(wipe.data()), wipe.size()});
        QVERIFY(r.cleared && std::string(r.text.begin(), r.text.end()) == "new");
    }

    void profile()
    {
        History h(16);
        const auto pcsr = Profile::counter();
        h.setVariables({pcsr});
        int asked = 0;
        Profile p([&](uint32_t a) {
            asked++;
            return a < 0x2000 ? CodePlace{"work", "/a/work.c", int(a & 0xF0) >> 4} : a < 0x3000 ? CodePlace{"memcpy", {}, 0} : CodePlace();
        });
        const double halted = 0xFFFFFFFF, gap = std::numeric_limits<double>::quiet_NaN();
        const auto add = [&](double t, std::initializer_list<double> pcs) {
            std::vector<double> rows;
            for (const double pc : pcs)
                rows.insert(rows.end(), {t++, pc});
            h.append({pcsr}, rows);
        };
        add(0, {0x1010, 0x1012, 0x1012, 0x1020, 0x2000, halted, gap, 0x9000});
        p.take(h);
        p.take(h); // nothing is counted twice
        auto r = p.all();
        QVERIFY(r.complete && !r.unsupported);
        QCOMPARE(r.samples, uint64_t(6));
        QCOMPARE(r.functions.size(), size_t(3));
        const auto &work = r.functions[0];
        QVERIFY(work.name == "work" && work.samples == 4 && work.lines.size() == 2);
        QVERIFY(work.lines[0].line == 1 && work.lines[0].samples == 3 && work.lines[0].address == 0x1012);
        QCOMPARE(asked, 5);
        // A part of it. The end does not belong to it.
        r = p.between(h, 3, 5);
        QCOMPARE(r.samples, uint64_t(2));
        QCOMPARE(asked, 5); // what is known is not looked up again
        // More than the history holds, in pieces.
        for (int i = 0; i < 10; i++) {
            add(8 + 10 * i, {0x2000, 0x2000, 0x2000, 0x2000, 0x2000, 0x2000, 0x2000, 0x2000, 0x2000, 0x2000});
            p.take(h);
        }
        r = p.all();
        QCOMPARE(r.samples, uint64_t(106));
        QVERIFY(r.functions[0].name == "memcpy" && r.functions[0].samples == 101 && r.functions[0].lines[0].address == 0x2000);
        h.clear(); // a new recording
        p.clear();
        add(0, {0, 0});
        p.take(h);
        QVERIFY(p.all().unsupported && p.all().samples == 2);
    }

    void functionSymbols()
    {
        const std::string elf = std::string(TEST_DATA) + "/kernel.elf";
        const auto all = probe::readFunctions(elf);
        const probe::SourceLines lines(elf);
        QVERIFY(std::is_sorted(all.begin(), all.end(), [](const auto &a, const auto &b) { return a.address < b.address; }));
        for (const auto &f : all)
            QVERIFY(!(f.address & 1) && !lines.symbol(f.address).empty());
        QVERIFY(probe::readFunctions("/nowhere").empty());
        QVERIFY(probe::SourceLines("/nowhere").symbol(0).empty());
    }

    void codeIndex()
    {
        const auto index = probe::readCodeIndex(std::string(TEST_DATA) + "/kernel.elf");
        QVERIFY(!index.functions.empty() && std::is_sorted(index.files.begin(), index.files.end()));
        int placed = 0;
        QFile source(TEST_DATA "/kernel.c");
        QVERIFY(source.open(QIODevice::ReadOnly));
        const auto lines = source.readAll().split('\n');
        for (const auto &f : index.functions)
            if (QString::fromStdString(f.file).endsWith("kernel.c")) {
                placed++;
                // Or that of its {, just below.
                const QByteArray near = lines.mid(std::max(0, f.line - 2), f.line > 1 ? 2 : 1).join('\n');
                QVERIFY2(f.line <= lines.size() && near.contains(f.name.c_str()), f.name.c_str());
            }
        QVERIFY(placed > 0);
        const auto rust = probe::readCodeIndex(std::string(TEST_DATA) + "/rust.elf");
        QVERIFY(std::any_of(rust.files.begin(), rust.files.end(), [](const auto &f) { return f.ends_with("rust.rs"); }));
        const auto none = probe::readCodeIndex("/nowhere");
        QVERIFY(none.functions.empty() && none.files.empty());
    }

    void cpuRegisters()
    {
        QCOMPARE(CpuPanel::meaning("xpsr", 0x6100000F), "-ZC--, SysTick");
        QCOMPARE(CpuPanel::meaning("xpsr", 0x89000000), "N---Q, thread mode");
        QCOMPARE(CpuPanel::meaning("xpsr", 0x01000013), "-----, interrupt 3");
        QVERIFY(CpuPanel::meaning("xpsr", 0x00000000).contains("not Thumb"));
        QCOMPARE(CpuPanel::meaning("control", 6), "privileged, on psp, uses the FPU");
        QCOMPARE(CpuPanel::meaning("primask", 1), "interrupts off");
        QCOMPARE(CpuPanel::meaning("lr", 0xFFFFFFBC), "return from an exception to thread mode, on psp");
        QCOMPARE(CpuPanel::meaning("lr", 0xFFFFFFF1), "return from an exception to a handler, on msp");
        QVERIFY(CpuPanel::meaning("lr", 0x20020001).isEmpty() && CpuPanel::meaning("r0", 1).isEmpty());
    }

    void registerMaps()
    {
        const QByteArray svd = R"(<?xml version="1.0"?><device><name>X</name><size>32</size><access>read-write</access><peripherals>
<peripheral><name>UART10</name><baseAddress>0x40001000</baseAddress></peripheral>
<peripheral derivedFrom="UART2"><name>UART9</name><baseAddress>0x40009000</baseAddress></peripheral>
<peripheral><name>UART2</name><description>A
   port</description><baseAddress>0x40002000</baseAddress><registers>
 <register><name>STAT</name><addressOffset>4</addressOffset><fields>
  <field><name>OR</name><bitOffset>19</bitOffset><bitWidth>1</bitWidth><modifiedWriteValues>oneToClear</modifiedWriteValues></field>
  <field><name>NZ</name><bitRange>[5:5]</bitRange><modifiedWriteValues>zeroToClear</modifiedWriteValues></field>
  <field><name>MODE</name><lsb>8</lsb><msb>10</msb><enumeratedValues><name>modes</name>
   <enumeratedValue><name>OFF</name><value>0</value></enumeratedValue><enumeratedValue><name>FAST</name><description>Quick</description><value>#101</value></enumeratedValue>
   <enumeratedValue><name>ANY</name><value>0b1xx</value></enumeratedValue></enumeratedValues></field>
  <field><name>MODE2</name><bitOffset>12</bitOffset><bitWidth>3</bitWidth><enumeratedValues derivedFrom="modes"/></field>
  <field><name>BUSY</name><bitOffset>0</bitOffset><access>read-only</access></field>
 </fields></register>
 <register><name>DATA</name><addressOffset>0</addressOffset><size>8</size><readAction>modify</readAction></register>
 <register><name>SET</name><addressOffset>1</addressOffset><size>8</size><access>write-only</access></register>
 <register><dim>3</dim><dimIncrement>4</dimIncrement><dimIndex>A,B,C</dimIndex><name>M%s</name><addressOffset>0x10</addressOffset></register>
 <cluster><dim>2</dim><dimIncrement>0x20</dimIncrement><name>CH[%s]</name><addressOffset>0x100</addressOffset>
  <register><name>CTRL</name><addressOffset>8</addressOffset><size>0x10</size></register>
  <register derivedFrom="CTRL"><name>CTRL2</name><addressOffset>10</addressOffset></register>
  <cluster><name>IN</name><addressOffset>0x10</addressOffset><register><name>V</name><addressOffset>4</addressOffset></register></cluster></cluster>
</registers></peripheral></peripherals></device>)";
        using Keep = RegisterMap::Field::Keep;
        const RegisterMap map = readRegisterMap(svd);
        QCOMPARE(map.peripherals.size(), size_t(3));
        QCOMPARE(map.peripherals[1].name, "UART9"); // before UART10
        const auto &p = map.peripherals[0];
        QCOMPARE(p.name, "UART2");
        QCOMPARE(p.description, "A port");
        QStringList names;
        for (const auto &r : p.registers)
            names << QStringLiteral("%1@%2/%3").arg(r.name).arg(r.address - p.base, 0, 16).arg(r.size);
        QCOMPARE(names.join(' '), "DATA@0/1 SET@1/1 STAT@4/4 MA@10/4 MB@14/4 MC@18/4 CH[0].CTRL@108/2 CH[0].CTRL2@10a/2 CH[0].IN.V@114/4 "
                                  "CH[1].CTRL@128/2 CH[1].CTRL2@12a/2 CH[1].IN.V@134/4");
        QVERIFY(p.registers[0].readChanges && !p.registers[2].readChanges);
        QVERIFY(!p.registers[1].readable && p.registers[1].writable);
        const auto &stat = p.registers[2];
        QCOMPARE(stat.fields.size(), size_t(5));
        const auto &busy = stat.fields[0], &nz = stat.fields[1], &mode = stat.fields[2], &mode2 = stat.fields[3], &flag = stat.fields[4];
        QVERIFY(busy.name == "BUSY" && !busy.writable && busy.readable);
        QVERIFY(mode.bit == 8 && mode.width == 3 && mode.keep == Keep::AsRead && mode.mask() == 0x700);
        QVERIFY(nz.bit == 5 && nz.keep == Keep::One && flag.keep == Keep::Zero);
        QCOMPARE(map.values[size_t(mode.values)].size(), size_t(2));
        QCOMPARE(map.values[size_t(mode.values)][1].value, 5u);
        QCOMPARE(mode2.values, mode.values);
        // Derived: the same registers, elsewhere.
        QCOMPARE(map.peripherals[1].registers.size(), p.registers.size());
        QCOMPARE(map.peripherals[1].registers[2].address, 0x40009004u);
        QCOMPARE(map.peripherals[1].registers[2].fields[3].values, mode.values);

        // Changing a field clears no flags.
        QCOMPARE(withField(stat, mode, 0x00083101, 5), 0x00003521u);
        QCOMPARE(withField(stat, flag, 0x00083101, 1), 0x00083121u);
        QCOMPARE(withField(stat, mode, 0, 0xFF), 0x00000720u);

        QVERIFY_THROWS_EXCEPTION(std::runtime_error, readRegisterMap("<device><peripherals><peripheral>"));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, readRegisterMap("<other/>"));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, readRegisterMap(""));
        // Things that go in circles, or nowhere.
        QCOMPARE(readRegisterMap("<device><peripherals><peripheral derivedFrom='B'><name>A</name></peripheral><peripheral derivedFrom='A'><name>B</name></peripheral>"
                                 "<peripheral derivedFrom='C'><name>C</name></peripheral><peripheral derivedFrom='gone'><name>D</name></peripheral></peripherals></device>").peripherals.size(), size_t(4));
    }

    void snapshots()
    {
        using namespace probe;
        FakeChip chip;
        chip.a.start = 0x10000000;
        for (size_t i = 0; i < chip.ram.size(); i++)
            chip.ram[i] = uint8_t(i * 7 + i / 251);
        chip.flash[5] = 1;
        for (uint8_t i = 0; i < 21; i++)
            chip.r[i] = 0x100u + i;
        chip.r[17] = 0x20008000; // just behind the RAM
        chip.r[18] = 0x30000000; // there is nothing
        CaptureProgress progress;
        const std::vector<Program::Segment> segments{{0x10000004, 0x1800, false}, {0x20001010, 0x20, true}};
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, capture(chip, chip, segments, progress)); // it runs
        chip.halted = true;
        CoreFile file = capture(chip, chip, segments, progress);
        const auto part = [](const CoreFile &f, uint32_t address) {
            for (const auto &s : f.memory)
                if (s.address == address)
                    return s.data;
            return Bytes();
        };
        QCOMPARE(part(file, 0x20000000), chip.ram); // all of it, though the program only mentions a little
        QCOMPARE(part(file, 0x10000000).size(), size_t(0x2000)); // but of the flash only what is used
        QCOMPARE(part(file, 0xE000ED00).size(), size_t(240));
        QCOMPARE(uint32_t(progress.bytes), 0xA000u);
        QCOMPARE(chip.resetCount, 0);
        // One segment from the RAM to somewhere far behind it, with a stack at the end.
        chip.r[17] = 0x20000100;
        file = capture(chip, chip, std::vector<Program::Segment>{{0x20000000, 0x1FFFF000, true}}, progress);
        QCOMPARE(part(file, 0x20000000), chip.ram);
        progress.cancel = true;
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, capture(chip, chip, segments, progress));

        // Peripheral registers: at their own size, and those that are not there cost no others.
        progress.cancel = false;
        CoreFile more;
        more.memory = {{0x10000000, Bytes(16)}, {0xE000ED00, Bytes(8)}};
        const uint32_t in = 0x20000400; // the fake chip has only memory
        const std::vector<RegisterGroup> groups{{"A", {{in, 4}, {in + 4, 4}, {in + 0x10, 2}, {in + 0x13, 1}}}, {"B", {{0x40000000, 4}, {in + 0x20, 4}}}, {"C", {{in + 4, 1}, {in + 0x20, 4}, {0x10000004, 4}}}};
        QCOMPARE(captureRegisters(chip, groups, more, progress), size_t(1));
        const auto ram = [&](uint32_t from, uint32_t to) { return Bytes(chip.ram.begin() + ptrdiff_t(from - 0x20000000), chip.ram.begin() + ptrdiff_t(to - 0x20000000)); };
        QCOMPARE(more.memory.size(), size_t(6));
        QVERIFY(part(more, in) == ram(in, in + 8) && part(more, in + 0x10) == ram(in + 0x10, in + 0x12) && part(more, in + 0x13).size() == 1 && part(more, in + 0x20) == ram(in + 0x20, in + 0x24));
        QVERIFY(part(more, 0x10000000) == Bytes(16) && std::is_sorted(more.memory.begin(), more.memory.end(), [](const auto &a, const auto &b) { return a.address < b.address; }));
        QCOMPARE(int(progress.group), -1);

        file.reason = RunControl::Reason::Watchpoint;
        file.reasonAddress = 0x20000010;
        file.taken = "2026-12-29 12:00:00";
        file.connection = "a\nprobe";
        file.programs = {{"/some where/a.elf", "abc", 1'766'000'000, {}}, {"/b.elf", "", 0, {1, 2, 3}}};
        file.registers[33] = 5;
        file.tasks = {0x20000100, 0x20000200};
        for (uint8_t i = 64; i < 96; i++)
            file.registers[i] = i * 3u;
        const Bytes bytes = writeCoreFile(file);
        QTemporaryDir dir;
        const QString path = dir.filePath("x.core");
        const auto save = [&](const Bytes &b) {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly) && f.write(reinterpret_cast<const char *>(b.data()), qint64(b.size())) == qint64(b.size()));
        };
        save(bytes);
        QVERIFY(isCoreFile(path.toStdString()) && !isCoreFile(TEST_DATA "/kernel.elf") && !isCoreFile("/nowhere"));
        const CoreFile back = readCoreFile(path.toStdString());
        QVERIFY(back.registers == file.registers && back.reason == file.reason && back.reasonAddress == file.reasonAddress);
        QCOMPARE(back.connection, std::string("a probe"));
        QCOMPARE(back.taken, file.taken);
        QCOMPARE(back.programs.size(), size_t(2));
        QCOMPARE(back.tasks, file.tasks);
        QVERIFY(back.programs[0].path == "/some where/a.elf" && back.programs[0].hash == "abc" && back.programs[1].hash.empty());
        QVERIFY(back.programs[0].built == 1766000000 && back.programs[0].copy.empty() && back.programs[1].copy == Bytes({1, 2, 3}));
        QCOMPARE(back.memory.size(), file.memory.size());
        for (size_t i = 0; i < back.memory.size(); i++)
            QVERIFY(back.memory[i].address == file.memory[i].address && back.memory[i].data == file.memory[i].data);

        // As a connection.
        const auto c = openCoreFile(path.toStdString());
        QVERIFY(c->recorded() && !c->liveReads() && c->core().state() == RunControl::State::Halted && c->core().hasFpu());
        QCOMPARE(c->name(), std::string("Snapshot x.core of 2026-12-29 12:00:00"));
        uint32_t address = 0;
        QVERIFY(c->core().reason(&address) == RunControl::Reason::Watchpoint && address == 0x20000010);
        QCOMPARE(c->core().readRegister(15), 0x10Fu);
        QCOMPARE(c->memory().readBytes(0x20007FFD, 3), Bytes(chip.ram.end() - 3, chip.ram.end()));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, c->memory().readBytes(0x20007FFD, 4));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, c->memory().read32(0x1FFFFFFC));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, c->memory().read32(0xFFFFFFFC));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, c->memory().write32(0x20000000, 0));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, c->memory().writeBytes(0x20000000, Bytes{1}));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, c->core().resume());
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, c->core().writeRegister(0, 1));

        { // of a RISC-V core, whose registers have other numbers
            CoreFile other;
            other.riscv = true;
            other.reason = RunControl::Reason::Fault;
            other.memory = {{0x40800000, Bytes(64, 7)}};
            for (uint8_t i = 0; i <= uint8_t(RunControl::Csr::Mscratch); i++)
                other.registers[i] = i ? 0x500u + i : 0;
            const Bytes whole = writeCoreFile(other);
            save(whole);
            QVERIFY(isCoreFile(path.toStdString()));
            const CoreFile read = readCoreFile(path.toStdString());
            QVERIFY(read.riscv && read.registers == other.registers && read.memory[0].data == other.memory[0].data);
            const auto core = openCoreFile(path.toStdString());
            QVERIFY(core->core().riscv() && !core->core().hasFpu() && core->core().pc() == 0x520);
            QVERIFY(core->core().reason() == RunControl::Reason::Fault);
            Bytes foreign = whole; // as if another program had written it
            const std::string name = "BMDEBUG";
            const auto at = std::search(foreign.begin(), foreign.end(), name.begin(), name.end());
            QVERIFY(at != foreign.end());
            *at = 'X';
            save(foreign);
            const CoreFile plain = readCoreFile(path.toStdString());
            QVERIFY(plain.riscv && plain.reason == RunControl::Reason::Fault && plain.registers.size() == 32 && plain.registers.at(32) == 0x520 && plain.registers.at(31) == 0x51F);
        }

        // Damaged files are refused or read, but nothing worse.
        for (const size_t size : {size_t(0), size_t(3), size_t(51), size_t(60), size_t(400), bytes.size() / 2}) {
            save(Bytes(bytes.begin(), bytes.begin() + ptrdiff_t(size)));
            QVERIFY_THROWS_EXCEPTION(std::runtime_error, readCoreFile(path.toStdString()));
        }
        std::mt19937 random(1);
        const Bytes small = writeCoreFile({false, {{0x20000000, Bytes(64)}}, file.registers, file.reason, 0, "", "", {}, {}});
        for (int i = 0; i < 3000; i++) {
            Bytes broken = small;
            for (int k = 0; k < 3; k++)
                broken[random() % (i % 2 ? 160 : broken.size())] = uint8_t(random());
            save(broken);
            try {
                readCoreFile(path.toStdString());
            } catch (const std::runtime_error &) {
            }
        }
    }

    void expressions()
    {
        const std::vector<Variable> all{{"a", 0x20000000}, {"b", 0x20000004, Type::I16}, {"m.x[2].y", 0x20000008, Type::F32}, {"f.c::n", 0x2000000C}, {"s:12", 0x20000010}};
        const auto find = [&](const std::string &name) {
            const auto it = std::find_if(all.begin(), all.end(), [&](const auto &v) { return v.name == name; });
            return it != all.end() ? std::optional(*it) : std::nullopt;
        };
        const auto value = [&](const char *text, double a = 7, double b = -2, double y = 0.5) {
            const Expression e(text, find);
            std::vector<double> in;
            for (const auto &v : e.inputs())
                in.push_back(v.name == "a" ? a : v.name == "b" ? b : y);
            return e.evaluate(in);
        };
        const std::pair<const char *, double> cases[] = {
            {"a", 7}, {"a-b", 9}, {" ( a + b ) * 0.1 ", 0.5}, {"a - b - 1", 8}, {"a / b / 2", -1.75}, {"1 + a * 2", 15}, {"-a + 1", -6}, {"a - -b", 5}, {"2 * -b", 4},
            {"m.x[2].y * a", 3.5}, {"m.x[2].y*m.x[2].y", 0.25}, {"f.c::n + a", 7.5}, {"s:12 - a", -6.5}, {"s:12*2", 1}, {"a & 3 | 8", 11}, {"a ^ 1", 6}, {"a >> 1", 3}, {"b >> 1", -1}, {"1 << a", 128},
            {"a + 1 << 2", 32}, {"a & 4 == 4", 1}, {"(a & 4) == 4", 1}, {"(a & 8) == 8", 0}, {"a > 6", 1}, {"a <= 6", 0}, {"a >= 7", 1}, {"a < b", 0}, {"a != 7", 0},
            {"a % 4", 3}, {"b % 4", -2}, {"a * 0x10", 112}, {"a + 0b101", 12}, {"a * 1e-3", 0.007}, {"a + .5", 7.5}, {"abs(b)", 2}, {"sqrt(a + 2)", 3},
            {"min(a, b) + max(a, b)", 5}, {"min(max(a, 1), 5)", 5}, {"atan2(0 * a, 1)", 0}, {"floor(a / 2)", 3}, {"log10(a + 93)", 2}, {"a - 7 + pow(2, 10)", 1024}, {"pow(b, 3)", -8}, {"pow(a + 2, 0.5)", 3}, {"log2(a + 1)", 3}, {"log(exp(a))", 7}, {"sin(0*a) + cos(0*a) + exp(0*a)", 2}};
        for (const auto &[text, expected] : cases)
            if (const double got = value(text); std::abs(got - expected) > 1e-12)
                QFAIL(qPrintable(QStringLiteral("%1 is %2, not %3").arg(text).arg(got).arg(expected)));
        for (const char *none : {"a / 0", "sqrt(b)", "a % 0", "1 << b", "log10(0 * a)", "min(sqrt(b), a)", "sqrt(b) == 1", "pow(b, 0.5)", "pow(sqrt(b), 0)", "pow(10, a * 100)", "log(0 * a)"})
            QVERIFY2(std::isnan(value(none)), none);
        QVERIFY(std::isnan(value("a == 3 | 1", std::nan(""))));

        for (const char *wrong : {"", " ", "a +", "a b", "a + * b", "(a", "a)", "c", "a + c", "3 + 4", "a..b", "s:", "s:1", "s:a", "s:12:12", "min(a)", "min(a, b, a)", "pow(a)", "nope(a)", "a && b", "a || b", "1.2.3 * a",
                                  "0x * a", "5a", "a = 3", "!a", "~a", "m.x[a]", "m.x", "a[", "a $ b", ",", "abs a", "abs()"}) {
            try {
                Expression(wrong, find);
                QFAIL(wrong);
            } catch (const std::runtime_error &e) {
                QVERIFY(std::strlen(e.what()) > 0);
            }
        }
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, Expression(std::string(100000, '(') + "a", find));
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, Expression(std::string(100000, '-') + "a", find));
        const Expression e(" a \t-  b*a ", find);
        QCOMPARE(e.result().name, "a - b*a");
        QCOMPARE(e.inputs(), (std::vector<Variable>{all[0], all[1]}));

        // As columns, next to the samples.
        std::vector<Variable> columns{all[1], all[0]};
        std::vector<double> rows{0.1, 2, 10, 0.2, 3, 20, 0.3, std::nan(""), 30};
        addResults({Expression("a - b", find), Expression("a + m.x[2].y", find)}, columns, rows);
        QCOMPARE(columns.size(), size_t(4));
        QCOMPARE(rows.size(), size_t(15));
        QVERIFY(rows[3] == 8 && rows[5] == 0.2 && rows[8] == 17 && std::isnan(rows[13]) && std::isnan(rows[4]) && rows[12] == 30);
        History h(8);
        h.setVariables({columns[2]});
        h.append(columns, rows);
        QVERIFY(h.value(0, 1) == 17);
        QBuffer out;
        QVERIFY(out.open(QIODevice::WriteOnly) && writeCsv(h, 0, 2, out));
        QCOMPARE(out.data(), QByteArray("time_s,a - b\n0.100000000,8\n0.200000000,17\n"));
    }

    void sysview()
    {
        using probe::TargetEvent, probe::SysviewDecoder, probe::formatMessage;
        using K = TargetEvent::Kind;
        std::vector<uint8_t> all(10, 0);
        const auto put = [&](std::vector<uint8_t> bytes) { all.insert(all.end(), bytes.begin(), bytes.end()); };
        put({10, 5});                                                        // the recording starts
        put({24, 12, 0x80, 0xB6, 0xDC, 5, 0x80, 0xB6, 0xDC, 5, 0x80, 0x80, 0x80, 1, 5}); // with a length that is too short for all
        std::vector<TargetEvent> out;
        QVERIFY_THROWS_EXCEPTION(std::runtime_error, SysviewDecoder().feed(all, out));
        out.clear();
        all.assign(10, 0);
        put({10, 5});
        put({24, 14, 0x80, 0xB6, 0xDC, 5, 0x80, 0xB6, 0xDC, 5, 0x80, 0x80, 0x80, 0x80, 2, 2, 5}); // 12 MHz twice, 0x20000000, shift 2
        put({14, 16, 'N', '=', 'a', ',', 'I', '#', '1', '5', '=', 'T', 'i', 'c', 'k', ',', 'I', '#', 0});
        put({9, 0x90, 3, 4, 3, 'o', 'n', 'e', 10});                          // task 0x20000640, priority 4
        put({4, 0x90, 3, 0xF4, 3});                                          // runs, 500 later
        put({2, 47, 1});
        put({40, 3, 1, 2, 3, 7});                                            // the kernel's own, of no use here
        put({3, 1});
        put({1, 0xF4, 3, 0x80, 0x80, 0x10});                                 // 501 lost, 0x40000 later
        put({26, 13, 5, 'n', '=', '%', 'd', '!', 1, 1, 0xFB, 0xFF, 0xFF, 0xFF, 0x0F, 2});
        put({31, 2, 0, 7, 1});                                               // a mark
        put({1, 0xF9, 3, 1});                                                // 5 more, as it counts on, and the first
        SysviewDecoder whole;
        whole.feed(all, out);
        QVERIFY(whole.whole() && whole.started());
        QCOMPARE(whole.frequency(), 12000000u);
        const std::vector<K> kinds{K::Started, K::InterruptNamed, K::TaskNamed, K::TaskRuns, K::InterruptEnter, K::InterruptExit, K::Lost, K::Message, K::Mark, K::Lost};
        QCOMPARE(out.size(), kinds.size());
        for (size_t i = 0; i < kinds.size(); i++)
            QVERIFY2(out[i].kind == kinds[i], qPrintable(QString::number(i)));
        QVERIFY(out[1].id == 15 && out[1].text == "Tick" && out[2].id == 0x20000640 && out[2].value == 4 && out[2].text == "one");
        QVERIFY(out[3].id == 0x20000640 && out[3].cycles == out[2].cycles + 500 && out[4].id == 47);
        QVERIFY(out[5].cycles == out[4].cycles + 8 && out[6].value == 501 && out[9].value == 6 && out[6].cycles == out[5].cycles + 0x40000);
        QCOMPARE(out[7].text, "n=-5!");
        QVERIFY(out[7].value == 1 && out[8].id == 7 && out[9].cycles == whole.clock());

        // The same in pieces of any size.
        for (size_t piece = 1; piece < 20; piece++) {
            SysviewDecoder d;
            std::vector<TargetEvent> again;
            for (size_t i = 0; i < all.size(); i += piece)
                d.feed(std::span(all).subspan(i, std::min(piece, all.size() - i)), again);
            QVERIFY(d.whole() && again.size() == out.size() && again.back().cycles == out.back().cycles && again[7].text == out[7].text);
        }
        // Damaged: it may complain or make something of it, but no more than that.
        uint32_t seed = 1;
        int complaints = 0;
        for (int round = 0; round < 20000; round++) {
            auto bad = all;
            for (int k = 0; k < 1 + round % 4; k++) {
                seed = seed * 1664525 + 1013904223;
                bad[(seed >> 8) % bad.size()] = uint8_t(seed >> 24);
            }
            std::vector<TargetEvent> some;
            try {
                SysviewDecoder().feed(bad, some);
            } catch (const std::runtime_error &) {
                complaints++;
            }
            QVERIFY(some.size() < 200);
        }
        QVERIFY(complaints > 100);

        const uint32_t n[] = {uint32_t(-7), 255, 65};
        QCOMPARE(formatMessage("%d %04x %c", n), "-7 00ff A");
        QCOMPARE(formatMessage("%5d|%-5u|%lu %%", n), "   -7|255  |65 %");
        QCOMPARE(formatMessage("%s %n %d %d %d %d", n), "%s %n -7 255 65 %d");
        QCOMPARE(formatMessage("%99999999d %.99f %", n), "%99999999d %.99f %");
        QCOMPARE(formatMessage("%*d", n), "%*d");
    }

    void recording()
    {
        using K = probe::TargetEvent::Kind;
        using W = EventLog::What;
        const std::vector<probe::Variable> v{{"a", 0x20000000, probe::Type::U32}, {"a * 2", 0, probe::Type::F64}, {"bits", 0x20000004, probe::Type::U8, 3, 2}};
        History h(1 << 10);
        h.setVariables(v);
        std::vector<double> rows;
        for (int i = 0; i < 1000; i++)
            for (const double x : {i * 0.1, i / 3.0, i == 990 ? std::nan("") : i * 2.0, double(i % 4)})
                rows.push_back(x);
        h.append(v, rows);
        Recording r;
        r.samples = {h, 89.9};
        r.slots_ = {2, 0, 7};
        r.resets = {1.5};
        r.events.add({{.kind = K::TaskNamed, .id = 1, .value = 3, .time = 0, .text = "one"}, {.kind = K::TaskRuns, .id = 1, .time = 1},
                      {.kind = K::TaskReady, .id = 2, .time = 2}, {.kind = K::TaskRuns, .id = 2, .time = 3}, {.kind = K::Message, .value = 1, .time = 4, .text = "early"},
                      {.kind = K::MarkStart, .id = 5, .time = 91}, {.kind = K::MarkStop, .id = 5, .time = 92}, {.kind = K::InterruptEnter, .id = 40, .time = 95},
                      {.kind = K::InterruptExit, .time = 96}, {.kind = K::Paused, .time = 97}});
        r.events.setName(EventLog::key(W::Interrupt, 40), "Timer");
        const EventLog whole = r.events;
        History code(1 << 10);
        code.setVariables({Profile::counter()});
        code.append({Profile::counter()}, std::vector<double>{90, 0x100, 91, 0x102, 92, 0x100});
        r.code = {code, 90.5};
        r.counts = {{0x100, 5}, {0x102, 1}, {0x104, uint64_t(1) << 40}};
        History written(1 << 10);
        written.setVariables({v[0]});
        written.append({v[0]}, std::vector<double>{90, 1, 90.5, 2, 91, 3});
        r.writes = {{written, 90.2}, {written, 0}};
        r.writeSlots = {1, 3};
        r.events.forgetBefore(90);
        QVERIFY(r.events.runs().size() == 4 && r.events.runs()[0].begin == 90 && r.events.waits().empty() && r.events.marked().size() == 1);
        const QByteArray packed = r.pack();
        const auto back = Recording::unpack(packed);
        QVERIFY(back && back->samples.variables == v && back->slots_ == r.slots_ && back->resets == r.resets && back->stream.rows.empty());
        QVERIFY(back->samples.rows.size() >= 400 && back->samples.rows.size() <= 408 && back->samples.rows.size() == r.samples.rows.size());
        QCOMPARE(std::memcmp(back->samples.rows.data(), r.samples.rows.data(), 8 * r.samples.rows.size()), 0);
        QVERIFY(back->writes.size() == 2 && back->writeSlots == r.writeSlots && back->writes[0].variables == std::vector{v[0]} && back->writes[0].rows == std::vector<double>({90.5, 2, 91, 3}));
        QVERIFY(back->counts == r.counts && back->code.rows == std::vector<double>({91, 0x102, 92, 0x100}));
        Profile profile([](uint32_t) { return CodePlace{"f", "f.c", 1}; });
        profile.restore(back->counts, 2);
        History kept(1 << 10);
        kept.setVariables({Profile::counter()});
        back->code.fill(kept);
        profile.take(kept); // these are in the counts
        QCOMPARE(profile.all().samples, (uint64_t(1) << 40) + 6);
        QCOMPARE(profile.between(kept, 0, 91.5).samples, uint64_t(1));
        const EventLog &e = back->events;
        QVERIFY(e.end() == 97 && e.events() == whole.events() && e.known() == whole.known() && e.rows() == whole.rows() && e.runs().size() == 4);
        QVERIFY(e.name(EventLog::key(W::Task, 1)) == "one" && e.name(EventLog::key(W::Interrupt, 40)) == "Timer" && e.notes().size() == 1 && e.notes()[0].text == "early");
        for (const auto &[k, s] : whole.stats())
            QVERIFY(e.stats().at(k).count == s.count && e.stats().at(k).total == s.total && e.stats().at(k).longestWaitAt == s.longestWaitAt);
        // Only the columns that are there get filled.
        History some(1 << 10);
        some.setVariables({v[2]});
        back->samples.fill(some);
        QVERIFY(some.end() == back->samples.rows.size() / 4 && some.value(0, some.end() - 1) == 999 % 4);

        // Whatever is wrong with it, it is refused or can be used.
        const QByteArray plain = qUncompress(packed);
        int old = 0;
        QVERIFY(!Recording::unpack({}) && !Recording::unpack(packed.left(packed.size() / 2)) && !Recording::unpack(QByteArray(8, char(0xFF))));
        for (qsizetype i = 0; i < plain.size(); i += 1 + (i > 200 && i < plain.size() - 900) * 37) {
            if (const auto x = Recording::unpack(qCompress(plain.left(i)))) { // as it was before there were profiles, and then writes
                QVERIFY(x->counts.isEmpty() == x->code.rows.empty() && x->counts.isEmpty() == !old && x->writes.empty() && x->events.runs().size() == 4);
                QVERIFY(old++ < 2);
            }
            for (const int with : {0xFF, 0x80, 0x01}) {
                QByteArray wrong = plain;
                wrong[i] = char(wrong[i] ^ with);
                if (const auto x = Recording::unpack(qCompress(wrong))) {
                    EventLog log = x->events;
                    log.forgetBefore(91);
                    History all(1 << 10);
                    all.setVariables(x->samples.variables);
                    x->samples.fill(all);
                    QVERIFY(all.end() == 0 || all.find(all.time(all.begin())) == all.begin());
                }
            }
        }
    }

    // A clock that nobody can read, seen through what comes over a connection now and then.
    // An interrupt that comes before the tick's handler has counted the tick.
    void sysviewTickTooOld()
    {
        using probe::TargetEvent, probe::SysviewDecoder;
        using K = TargetEvent::Kind;
        std::vector<uint8_t> all(10, 0);
        const auto number = [&](uint32_t v) {
            for (; v > 127; v >>= 7)
                all.push_back(uint8_t(v | 128));
            all.push_back(uint8_t(v));
        };
        uint32_t clock = 0;
        const auto put = [&](uint32_t at, std::initializer_list<uint32_t> event) {
            for (const uint32_t n : event)
                number(n);
            number(at - clock); // wraps if that is before
            clock = at;
        };
        put(5, {10});
        for (const uint32_t t : {1000u, 13000u, 25010u, 37000u}) {
            put(t + 20, {2, 15});
            put(t + 60, {3});
        }
        // The timer interrupt is at 49005 to 49300, but it reads a tick less until the handler goes on.
        put(37005, {2, 47});
        put(37300, {3});
        put(49320, {2, 15});
        put(49360, {3});
        put(50000, {2, 47});
        put(50100, {3});
        put(50100u + (1u << 31) + 5, {2, 47}); // long after, not before
        std::vector<TargetEvent> out;
        SysviewDecoder d;
        for (const uint8_t b : all)
            d.feed({&b, 1}, out);
        QCOMPARE(out.size(), 16u);
        const auto near = [&](size_t i, uint32_t t) { return std::abs(int(out[i].cycles - t)) < 100; };
        QVERIFY(out[8].cycles == 37060 && out[9].kind == K::InterruptEnter && out[9].id == 47 && near(9, 49005) && near(10, 49300));
        QCOMPARE(out[10].cycles - out[9].cycles, 295u);
        QVERIFY(out[11].cycles == 49320 && out[13].cycles == 50000 && out[15].cycles == 50105 + (1u << 31));
        QVERIFY(d.clock() == clock && d.corrected() == clock);
    }

    // The tick's handler does not start at the same time in each, and the others come right before and after.
    void sysviewTickJitters()
    {
        std::vector<uint8_t> all(10, 0);
        const auto number = [&](uint32_t v) {
            for (; v > 127; v >>= 7)
                all.push_back(uint8_t(v | 128));
            all.push_back(uint8_t(v));
        };
        uint32_t clock = 0;
        std::vector<uint32_t> real;
        const auto put = [&](uint32_t at, bool counted, std::initializer_list<uint32_t> event) {
            for (const uint32_t n : event)
                number(n);
            const uint32_t read = counted ? at : at - 12000;
            number(read - clock);
            clock = read;
            real.push_back(at);
        };
        put(5, true, {10});
        std::srand(1);
        for (uint32_t t = 12000; t < 12000 * 2000; t += 12000) {
            const auto some = [](int most) { return uint32_t(std::rand() % most); };
            uint32_t begins = t + 10 + some(90);
            if (t > 50 * 12000 && t / 12000 % 3 == 0) {
                put(t - 1 - some(4), true, {3}); // the timer's interrupt comes when something else has just ended
                put(t + some(4), false, {2, 47});
                put(t + 300, false, {3});
                begins = t + 301 + some(4);
            }
            put(begins, true, {2, 15});
            put(begins + 40, true, {3});
        }
        std::vector<probe::TargetEvent> out;
        probe::SysviewDecoder d;
        d.feed(all, out);
        QCOMPARE(out.size(), real.size());
        int worst = 0, back = 0;
        for (size_t i = 0; i < real.size(); i++) {
            worst = std::max(worst, std::abs(int(out[i].cycles - real[i])));
            back += i && int(out[i].cycles - out[i - 1].cycles) < 0;
        }
        QVERIFY2(worst < 100 && back == 0, qPrintable(QString("%1 off, %2 times back").arg(worst).arg(back)));
    }

    void foreignClock_data()
    {
        QTest::addColumn<double>("real");
        QTest::addColumn<double>("said");
        QTest::addColumn<double>("round");
        QTest::addColumn<double>("within"); // how exact it has to be after a while
        QTest::newRow("as it says") << 48e6 << 48e6 << 0.005 << 0.0005;
        QTest::newRow("a little off") << 48.3e6 << 48e6 << 0.005 << 0.003;
        QTest::newRow("slow connection") << 47.9e6 << 48e6 << 0.08 << 0.03;
        QTest::newRow("wrong") << 48e6 << 12e6 << 0.005 << 0.003;
        QTest::newRow("not said") << 48e6 << 0.0 << 0.005 << 0.003;
        QTest::newRow("ticks") << 1000.0 << 1000.0 << 0.005 << 0.0015;
    }
    void foreignClock()
    {
        QFETCH(double, real);
        QFETCH(double, said);
        QFETCH(double, round);
        QFETCH(double, within);
        std::mt19937 random(1);
        std::uniform_real_distribution<double> part(0, 1);
        probe::ForeignClock clock(said);
        QVERIFY(!clock.ready());
        const auto count = [&](double t) { return uint32_t(int64_t(t * real) + 0xF0000000ll); }; // wraps
        double worst = 0, soon = 0, length = 0;
        const auto go = [&](double begin, double end) {
            for (double t = begin; t < end;) {
                const double next = t + round * (0.7 + part(random)), event = t + (next - t) * part(random);
                clock.saw(count(event), t, next);
                if (clock.ready() && t > begin + 3) {
                    // It gets that exact slowly, so that lengths stay right.
                    if (const double off = std::abs(clock.at(count(event)) - event); t > begin + 60)
                        worst = std::max(worst, off);
                    else
                        soon = std::max(soon, off);
                    length = std::max(length, std::abs(clock.at(count(event)) - clock.at(count(event) - uint32_t(real / 100)) - 0.01));
                }
                t = next;
            }
        };
        go(1, 200);
        QVERIFY(clock.ready());
        QVERIFY2(worst < within, qPrintable(QString::number(worst)));
        QVERIFY2(length < 0.01 * 0.007, qPrintable(QString::number(length)));
        QVERIFY2(std::abs(clock.hz() / real - 1) < 0.003, qPrintable(QString::number(clock.hz())));
        // It stood still, and so did what it counts.
        clock.stopped();
        QVERIFY(!clock.ready());
        go(200, 300);
        QVERIFY2(soon < 0.006 + 1.3 * round, qPrintable(QString::number(soon)));
        QVERIFY2(worst < within, qPrintable(QString::number(worst)));
    }

    // Whether the time stamps are the cycle counter's has to show first. Else what comes until then gets any time at all,
    // and later events cannot be before that.
    void eventsFindTheirClock_data()
    {
        QTest::addColumn<bool>("own");
        QTest::newRow("cycle counter") << false;
        QTest::newRow("another clock") << true;
    }
    void eventsFindTheirClock()
    {
        QFETCH(bool, own);
        struct Ram final : probe::Memory {
            std::vector<uint8_t> bytes = std::vector<uint8_t>(0x1000);
            std::vector<uint32_t> batch(std::span<const Op> ops) override
            {
                std::vector<uint32_t> out;
                for (const Op &op : ops) {
                    if (op.write)
                        std::memcpy(&bytes.at(op.address), &op.value, 4);
                    for (uint32_t i = 0; !op.write && i < op.words; i++) {
                        out.push_back(0);
                        std::memcpy(&out.back(), &bytes.at(op.address + 4 * i), 4);
                    }
                }
                return out;
            }
            void repeat(std::span<const uint32_t>, const std::function<bool(std::span<const uint32_t>)> &, bool, Errands *) override { }
            probe::Bytes readBytes(uint32_t a, uint32_t n) override { return {bytes.begin() + a, bytes.begin() + a + n}; }
            void writeBytes(uint32_t a, std::span<const uint8_t> d) override { std::copy(d.begin(), d.end(), bytes.begin() + a); }
            void write32(uint32_t a, uint32_t v) override { put(a, v); }
            void put(uint32_t a, uint32_t v) { std::memcpy(&bytes.at(a), &v, 4); }
            uint32_t get(uint32_t a) const { uint32_t v; std::memcpy(&v, &bytes.at(a), 4); return v; }
        } ram;
        constexpr uint32_t kBlock = 0x100, kUp = kBlock + 24, kDown = kUp + 24, kLast = 0x80, kName = 0x90, kData = 0x400, kSize = 0x400;
        std::memcpy(&ram.bytes[kBlock], "SEGGER RTT", 10);
        std::memcpy(&ram.bytes[kName], "SysView", 7);
        ram.put(kBlock + 16, 1);
        ram.put(kBlock + 20, 1);
        for (const uint32_t d : {kUp, kDown}) {
            ram.put(d, kName);
            ram.put(d + 4, d == kUp ? kData : 0xC00);
            ram.put(d + 8, d == kUp ? kSize : 16);
        }
        probe::EventReader reader(probe::EventSource{kBlock, kLast, 0});
        QVERIFY(reader.open(ram));

        const double hz = 12e6, otherHz = 48e6;
        const auto stamp = [&](double t) { return own ? uint32_t(int64_t(t * otherHz) + 0x30000000ll) : uint32_t(int64_t(t * hz)); };
        uint32_t last = stamp(0);
        const auto record = [&](std::vector<uint8_t> event, double t) {
            uint32_t delta = stamp(t) - last;
            last += delta;
            do
                event.push_back(uint8_t((delta & 0x7F) | (delta > 0x7F ? 0x80 : 0)));
            while (delta >>= 7);
            for (const uint8_t b : event) {
                ram.bytes[kData + ram.get(kUp + 12)] = b;
                ram.put(kUp + 12, (ram.get(kUp + 12) + 1) % kSize);
            }
            ram.put(kLast, last);
        };
        std::vector<probe::TargetEvent> found;
        std::vector<double> really;
        double t = 1;
        record({10}, t);
        const uint32_t says = uint32_t(own ? otherHz : hz);
        record({24, 7, uint8_t(says | 0x80), uint8_t(says >> 7 | 0x80), uint8_t(says >> 14 | 0x80), uint8_t(says >> 21 & 0x7F), 1, 0, 2}, t);
        for (int round = 0; round < 600; round++) {
            const double began = t;
            std::vector<uint8_t> data;
            for (const auto &r : reader.reads(8192)) {
                const auto part = ram.readBytes(r.address, r.bytes);
                data.insert(data.end(), part.begin(), part.end());
            }
            if (round > 5 && round % 3) { // quiet at first, so that nothing tells yet
                record({2, 40}, t + 0.001);
                really.push_back(t + 0.001);
                record({3}, t + 0.0011);
            }
            t += 0.002;
            std::vector<probe::Memory::Op> ops;
            if (const auto ack = reader.acknowledge())
                ram.batch({&*ack, 1});
            reader.addStatus(ops);
            const auto status = ram.batch(ops);
            QCOMPARE(status.size(), size_t(probe::EventReader::kStatusWords));
            QVERIFY(reader.finish(data, status.data(), uint32_t(int64_t(t * hz)), began, t, hz, found));
        }
        QCOMPARE(reader.otherClock(), own);
        size_t n = 0;
        double worst = 0;
        for (const auto &e : found)
            if (e.kind == probe::TargetEvent::Kind::InterruptEnter)
                worst = std::max(worst, std::abs(e.time - really.at(n++)));
        QVERIFY2(n > 350 && worst < (own ? 0.003 : 1e-5), qPrintable(QStringLiteral("%1 events, off by %2").arg(n).arg(worst)));
    }

    // When more is known of it, what comes next can seem earlier than what was shown already. It must not be squeezed
    // into no time at all then, or it is missing from the timeline.
    void foreignClockKeepsLengths()
    {
        double shortest = 1;
        for (unsigned seed = 0; seed < 20; seed++) {
            std::mt19937 random(seed);
            std::uniform_real_distribution<double> part(0, 1);
            const double real = 48e6 * (1 + (part(random) - 0.5) * 0.002), length = 34e-6;
            const auto count = [&](double t) { return uint32_t(int64_t(t * real) + 0xF0000000ll); };
            probe::ForeignClock clock(48e6);
            double latest = 0, next = 0;
            for (double t = 1; t < 16;) {
                const double end = t + (part(random) < 0.1 ? 0.05 * part(random) : 0.002 * (0.5 + part(random))); // the computer is busy now and then
                std::vector<double> begins;
                for (next = std::max(next, t); next + length < end - 1e-4; next += 250e-6 * (0.6 + 0.8 * part(random)))
                    begins.push_back(next);
                if (!begins.empty()) {
                    clock.saw(count(begins.back() + length), t, end);
                    for (const double b : clock.ready() ? begins : std::vector<double>()) {
                        const double from = std::max(latest, clock.at(count(b)));
                        latest = std::max(from, clock.at(count(b + length)));
                        shortest = std::min(shortest, (latest - from) / length);
                    }
                    if (clock.ready())
                        clock.used(count(begins.back() + length), latest);
                }
                t = end;
            }
        }
        QVERIFY2(shortest > 0.4, qPrintable(QString::number(shortest)));
    }

    // It stops while the core sleeps, so what it says of longer times is wrong. But what is recorded still
    // appears when it came.
    void foreignClockThatSleeps()
    {
        std::mt19937 random(2);
        std::uniform_real_distribution<double> part(0, 1);
        probe::ForeignClock clock(1e6);
        double asleep = 0, worst = 0;
        for (double t = 0; t < 20;) {
            const double nap = part(random) < 0.3 ? 0.2 * part(random) : 0;
            asleep += nap;
            const double next = t + nap + 0.005, event = t + nap + 0.004 * part(random);
            clock.saw(uint32_t(int64_t((event - asleep) * 1e6)), t, next);
            const double told = !clock.ready() ? 0 : clock.at(uint32_t(int64_t((event - asleep) * 1e6)));
            QVERIFY2(!clock.ready() || (told >= t - 0.006 && told <= next + 0.006), qPrintable(QStringLiteral("%1 in %2 to %3").arg(told, 0, 'f', 7).arg(t, 0, 'f', 7).arg(next, 0, 'f', 7)));
            worst = std::max(worst, std::abs(clock.hz() / 1e6 - 1));
            t = next;
        }
        QVERIFY2(worst < 0.9, qPrintable(QString::number(worst)));
    }

    void eventLog()
    {
        using probe::TargetEvent, probe::SysviewDecoder, probe::formatMessage;
        using K = TargetEvent::Kind;
        using W = EventLog::What;
        const auto at = [](double t, K kind, uint32_t id = 0, uint32_t value = 0, const char *text = "") { return TargetEvent{kind, id, value, 0, t, text}; };
        EventLog log;
        log.add({at(0, K::TaskNamed, 1, 2, "one"), at(0, K::TaskNamed, 2, 5, "two"), at(1, K::TaskRuns, 1), at(2, K::InterruptEnter, 15), at(2.25, K::InterruptEnter, 40),
                 at(2.5, K::InterruptExit), at(2.75, K::TaskReady, 2), at(3, K::InterruptToScheduler), at(3.5, K::TaskRuns, 2), at(4.5, K::TaskWaits, 2),
                 at(5, K::TaskRuns, 1), at(6, K::Idle)});
        const auto s = [&](W what, uint32_t id = 0) { return log.stats().at(EventLog::key(what, id)); };
        // One ran from 1 to 2 and from 5 to 6. What came in between is counted elsewhere.
        QVERIFY(s(W::Task, 1).total == 2 && s(W::Task, 1).count == 2 && s(W::Task, 1).longest == 2.5);
        QVERIFY(s(W::Interrupt, 15).total == 0.75 && s(W::Interrupt, 15).longest == 1 && s(W::Interrupt, 15).longestAt == 2);
        QVERIFY(s(W::Interrupt, 40).total == 0.25 && s(W::Scheduler).total == 0.5);
        QVERIFY(s(W::Task, 2).total == 1.5 && s(W::Task, 2).longestWait == 0.75);
        QVERIFY(s(W::Task, 1).longestWait == 1.5 && log.waits().size() == 2 && log.known() == 5);
        const std::vector<EventLog::Key> rows{EventLog::key(W::Interrupt, 15), EventLog::key(W::Interrupt, 40), EventLog::key(W::Task, 2), EventLog::key(W::Task, 1), EventLog::key(W::Idle), EventLog::key(W::Scheduler)};
        QVERIFY(log.rows() == rows);
        QCOMPARE(log.name(rows[2]), "two");
        QCOMPARE(log.unnamedInterrupts(), (std::vector<uint32_t>{15, 40}));

        // One that waits for something without a word, as with FreeRTOS, is not kept waiting.
        EventLog quiet;
        quiet.add({at(1, K::TaskRuns, 2), at(2, K::TaskRuns, 1), at(8, K::TaskReady, 2), at(8.5, K::TaskRuns, 2)});
        QVERIFY(quiet.stats().at(EventLog::key(W::Task, 2)).longestWait == 0.5 && quiet.waits().size() == 1);

        // A pause does not count, and what it cuts in two is not the longest.
        log.startOver();
        log.add({at(7, K::InterruptEnter, 15), at(7.5, K::Paused), at(100, K::Resumed), at(100.5, K::InterruptExit), at(101, K::TaskRuns, 1)});
        QVERIFY(s(W::Interrupt, 15).total == 1 && s(W::Interrupt, 15).longest == 0 && log.known() < 4);
        // After a loss, nothing is known until something begins.
        log.startOver();
        log.add({at(102, K::Lost, 0, 9), at(103, K::InterruptExit), at(104, K::InterruptEnter, 40), at(105, K::InterruptExit), at(106, K::TaskRuns, 2), at(107, K::Idle)});
        QVERIFY(log.lost() == 9 && s(W::Interrupt, 40).total == 1 && s(W::Task, 2).total == 1);
        QVERIFY(!log.stats().contains(EventLog::key(W::Interrupt, 15)) && log.notes().back().level == EventLog::Note::Level::Lost);
        // Marks and timers.
        log.add({at(108, K::MarkNamed, 3, 0, "load"), at(108, K::MarkStart, 3), at(110, K::MarkStop, 3), at(110, K::MarkStop, 3), at(111, K::Mark, 3), at(112, K::TaskRuns, 1),
                 at(113, K::TimerEnter, 8), at(114, K::TaskRuns, 2), at(115, K::TaskRuns, 1), at(116, K::TimerExit), at(117, K::Message, 0, 1, "hey")});
        QVERIFY(s(W::Mark, 3).total == 2 && s(W::Mark, 3).count == 1 && log.marked().size() == 1);
        QVERIFY(s(W::Timer, 8).total == 2 && s(W::Timer, 8).longest == 3);
        QVERIFY(log.notes().size() == 3 && log.notes()[1].text == "load" && log.notes()[2].level == EventLog::Note::Level::Warning);
        log.clear();
        QVERIFY(log.runs().empty() && log.stats().empty() && log.name(rows[2]) == "two");
    }

    // As the assembler has them; checked against objdump for whole programs, too.
    void exits()
    {
        using Exits = std::vector<uint32_t>;
        const auto exits = [](std::vector<uint8_t> code) { return probe::codeExits(0x1000, code); };
        QCOMPARE(exits({0x00, 0xBF, 0x01, 0x3B}), Exits{0x1004});                           // nop; subs
        QCOMPARE(exits({0x00, 0xBF, 0x01, 0x3B, 0xFC, 0xD1}), Exits{0x1006});               // and bne to the nop: a loop
        QCOMPARE(exits({0xFE, 0xD0}), (Exits{0x1002}));                                     // beq to itself
        QCOMPARE(exits({0x01, 0xD0}), (Exits{0x1006, 0x1002}));                             // beq
        QCOMPARE(exits({0xFD, 0xE7}), (Exits{0xFFE, 0x1002}));                              // b
        QCOMPARE(exits({0x0B, 0xB1}), (Exits{0x1006, 0x1002}));                             // cbz
        QCOMPARE(exits({0x00, 0xF0, 0xDE, 0xF8}), (Exits{0x11C0, 0x1004}));                 // bl
        QCOMPARE(exits({0xFF, 0xF7, 0xFE, 0xFF}), Exits{0x1004});                           // bl to itself
        QCOMPARE(exits({0x00, 0xF0, 0xDE, 0x80}), (Exits{0x11C0, 0x1004}));                 // beq.w
        QCOMPARE(exits({0xBF, 0xF3, 0x4F, 0x8F}), Exits{0x1004});                           // dsb
        QCOMPARE(exits({0xDF, 0xF8, 0x04, 0x30}), Exits{0x1004});                           // ldr.w r3
        for (const auto &code : std::vector<std::vector<uint8_t>>{{0x70, 0x47}, {0x10, 0xBD}, {0x98, 0x47}, {0x87, 0x46}, {0x00, 0xDF}, {0x00, 0xBE}, // bx, pop, blx, mov, svc, bkpt
                                                                  {0xDF, 0xF8, 0x04, 0xF0}, {0xBD, 0xE8, 0x10, 0x80}, {0xDF, 0xE8, 0x03, 0xF0}, // ldr.w, pop.w, tbb
                                                                  {0x00}, {0x00, 0xF0}}) // cut off
            QVERIFY(!exits(code));
    }
};

QTEST_GUILESS_MAIN(UnitTest)
#include "unit_test.moc"
