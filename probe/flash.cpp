#include "probe/flash.h"
#include "probe/log.h"
#include "probe/elf_format.h"
#include "probe/pause.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <stdexcept>

namespace probe {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t VTOR = 0xE000ED08, AIRCR = 0xE000ED0C, ICSR = 0xE000ED04, SYST_CSR = 0xE000E010, NVIC_ICER = 0xE000E180,
                   NVIC_ICPR = 0xE000E280;


std::string hex(uint32_t v)
{
    char text[12];
    std::snprintf(text, sizeof text, "0x%08x", v);
    return text;
}

// Bounds-checked access to a 32-bit little-endian ELF.
class Elf {
public:
    explicit Elf(std::span<const uint8_t> data) : m_data(data)
    {
        if (data.size() < sizeof(Elf32_Ehdr) || std::memcmp(data.data(), ELFMAG, SELFMAG) != 0 || data[EI_CLASS] != ELFCLASS32 ||
            data[EI_DATA] != ELFDATA2LSB)
            throw std::runtime_error("not a 32-bit ARM or RISC-V ELF");
        header = get<Elf32_Ehdr>(0);
        if (header.e_machine != EM_ARM && header.e_machine != EM_RISCV)
            throw std::runtime_error("not a 32-bit ARM or RISC-V ELF");
    }
    template <typename T> T get(size_t offset) const
    {
        T t;
        std::memcpy(&t, part(offset, sizeof t).data(), sizeof t);
        return t;
    }
    std::span<const uint8_t> part(size_t offset, size_t size) const
    {
        if (offset > m_data.size() || size > m_data.size() - offset)
            throw std::runtime_error("the ELF is damaged");
        return m_data.subspan(offset, size);
    }
    std::vector<Elf32_Phdr> loads() const
    {
        std::vector<Elf32_Phdr> list;
        for (size_t i = 0; i < header.e_phnum; i++)
            if (const auto p = get<Elf32_Phdr>(header.e_phoff + i * sizeof(Elf32_Phdr)); p.p_type == PT_LOAD)
                list.push_back(p);
        return list;
    }
    std::vector<Elf32_Shdr> sections() const
    {
        std::vector<Elf32_Shdr> list;
        for (size_t i = 0; i < header.e_shnum; i++)
            list.push_back(get<Elf32_Shdr>(header.e_shoff + i * sizeof(Elf32_Shdr)));
        return list;
    }
    std::string text(size_t offset) const
    {
        std::string s;
        for (char c; (c = char(get<uint8_t>(offset))) != 0; offset++)
            s += c;
        return s;
    }
    std::map<std::string, uint32_t> functions() const
    {
        std::map<std::string, uint32_t> found;
        const auto all = sections();
        for (const auto &s : all)
            if (s.sh_type == SHT_SYMTAB && s.sh_link < all.size())
                for (uint32_t at = 0; at + sizeof(Elf32_Sym) <= s.sh_size; at += sizeof(Elf32_Sym)) {
                    const auto sym = get<Elf32_Sym>(s.sh_offset + at);
                    const int type = ELF32_ST_TYPE(sym.st_info);
                    if (sym.st_name && sym.st_shndx != SHN_UNDEF && (type == STT_FUNC || type == STT_NOTYPE || type == STT_OBJECT))
                        found.emplace(text(all[s.sh_link].sh_offset + sym.st_name), sym.st_value);
                }
        return found;
    }
    Elf32_Ehdr header;

private:
    std::span<const uint8_t> m_data;
};

// The descriptor of an FLM, up to its list of sectors.
struct __attribute__((packed)) Device {
    uint16_t version;
    char name[128];
    uint16_t type;
    uint32_t start, size, pageSize, reserved;
    uint8_t empty, padding[3];
    uint32_t programMs, eraseMs;
};
static_assert(sizeof(Device) == 160);

// One algorithm in the target's RAM.
class Routines {
public:
    Routines(Memory &m, RunControl &c, const FlashAlgorithm &a) : m_memory(m), m_core(c), m_a(a)
    {
        m_code = a.ramStart + a.kReturn;
        m_stack = m_buffer = a.ramStart + a.stackEnd();
        if (a.ramNeeded() > a.ramSize)
            throw std::runtime_error("the flash routines for " + a.name + " do not fit in the RAM set aside for them");
        Bytes blob; // breakpoints to return to
        for (uint32_t i = 0; i < a.kReturn; i += 2)
            for (const int b : {a.riscv ? 0x02 : 0x00, a.riscv ? 0x90 : 0xBE})
                blob.push_back(uint8_t(b));
        blob.insert(blob.end(), a.code.begin(), a.code.end());
        blob.resize((blob.size() + 3) & ~size_t(3));
        Bytes before;
        try { // some RAM cannot be read before it is written
            before = m_memory.readBytes(a.ramStart, uint32_t(blob.size()));
        } catch (const std::exception &) {
            m_memory.clearErrors();
        }
        m_memory.writeBytes(a.ramStart, blob);
        if (const Bytes now = m_memory.readBytes(a.ramStart, uint32_t(blob.size())); now != blob)
            refuse(before, blob, now);
    }

    void map() { call("read", *m_a.map, {0, 0, 0}, 2000); }
    void init(uint32_t why) { call("prepare", m_a.init, {m_a.start, 0, why}, 2000); }
    void uninit(uint32_t why)
    {
        if (m_a.uninit != ~0u)
            call("finish", m_a.uninit, {why, 0, 0}, 2000);
    }
    void erase(uint32_t address) { call("erase", m_a.eraseSector, {address, 0, 0}, 2 * m_a.eraseMs + 1000, address); }
    void program(uint32_t address, std::span<const uint8_t> page)
    {
        m_memory.writeBytes(m_buffer, page);
        call("write", m_a.programPage, {address, uint32_t(page.size()), m_buffer}, 2 * m_a.programMs + 1000, address);
    }

private:
    // The RAM does not hold the routines. Says as much as can be told about why.
    [[noreturn]] void refuse(const Bytes &before, const Bytes &wanted, const Bytes &now)
    {
        const auto differ = [](const Bytes &a, const Bytes &b) {
            size_t n = 0;
            for (size_t i = 0; i < a.size(); i++)
                n += a[i] != b[i];
            return n;
        };
        const auto word = [](const Bytes &b, size_t at) {
            uint32_t v = 0;
            std::memcpy(&v, &b[at], 4);
            return hex(v);
        };
        const size_t first = size_t(std::mismatch(now.begin(), now.end(), wanted.begin()).first - now.begin()) & ~size_t(3);
        std::string text = "the RAM at " + hex(m_a.ramStart) + " does not hold what was written to it: " + std::to_string(differ(now, wanted)) + " of " +
                           std::to_string(wanted.size()) + " bytes are wrong. At " + hex(m_a.ramStart + uint32_t(first)) + " it has " + word(now, first) + ", not " +
                           word(wanted, first);
        const bool running = m_core.state() != RunControl::State::Halted;
        pauseFor(std::chrono::milliseconds(20));
        bool changes = false;
        try {
            changes = m_memory.readBytes(m_a.ramStart, uint32_t(wanted.size())) != now;
        } catch (const std::exception &) { // what is known already says more
        }
        if (running)
            text += ". The core runs, though it was halted";
        else if (changes)
            text += ". It changes by itself, so something else on the chip is using it";
        else if (now == before)
            text += ". The writing changed nothing, as if there is no RAM or it is protected";
        text += ". The routines are for \"" + m_a.name + "\". Is that the right chip?";
        m_memory.explain();
        throw std::runtime_error(text);
    }

    void call(const char *what, uint32_t function, std::array<uint32_t, 3> arguments, uint32_t timeoutMs, std::optional<uint32_t> where = {})
    {
        const std::string failed = std::string("could not ") + what + " the flash" + (where ? " at " + hex(*where) : std::string());
        const uint8_t first = m_a.riscv ? 10 : 0, pcNumber = m_a.riscv ? uint8_t(RunControl::kRiscvPc) : 15; // a0 or r0
        for (uint8_t i = 0; i < 3; i++)
            m_core.writeRegister(first + i, arguments[i]);
        if (m_a.riscv) {
            m_core.writeRegister(1, m_a.ramStart); // ra
            m_core.writeRegister(2, m_stack & ~15u);
        } else if (!m_ready) {
            m_core.writeRegister(3, 0);
            m_core.writeRegister(20, 1); // main stack, privileged, no interrupts
            // Routines leave these as they found them.
            m_core.writeRegister(9, m_code + m_a.staticBase);
            m_core.writeRegister(13, m_stack);
            m_core.writeRegister(16, 0x01000000);
            m_ready = true;
        }
        if (!m_a.riscv)
            m_core.writeRegister(14, m_a.ramStart | 1);
        m_core.writeRegister(pcNumber, (m_code + function) & ~1u);
        m_core.resume();
        const auto end = Clock::now() + std::chrono::milliseconds(timeoutMs);
        while (m_core.state() != RunControl::State::Halted)
            if (Clock::now() > end) {
                m_core.halt();
                throw std::runtime_error(failed + ": it takes too long");
            }
        const uint32_t pc = m_core.pc();
        if (pc < m_a.ramStart || pc >= m_a.ramStart + 8)
            throw std::runtime_error(failed + ": the routine crashed at " + hex(pc));
        if (const uint32_t error = m_core.readRegister(first))
            throw std::runtime_error(failed + ": error " + std::to_string(error) + ". It may be protected");
    }

    Memory &m_memory;
    RunControl &m_core;
    const FlashAlgorithm &m_a;
    uint32_t m_code, m_stack, m_buffer;
    bool m_ready = false;
};

struct Sector {
    uint32_t address, size;
    Bytes now, wanted;
    bool readable = true;
};

Sector sectorAt(const FlashAlgorithm &a, uint32_t address)
{
    const uint32_t offset = address - a.start;
    const FlashAlgorithm::Sectors *in = &a.sectors.front();
    for (const auto &s : a.sectors)
        if (s.offset <= offset)
            in = &s;
    return {a.start + in->offset + (offset - in->offset) / in->size * in->size, in->size, {}, {}, true};
}

void check(ProgramProgress &p)
{
    if (p.cancel)
        throw std::runtime_error("cancelled. The program in flash is not complete");
}

void begin(ProgramProgress &p, ProgramProgress::Step step, size_t total)
{
    p.done = 0;
    p.total = uint32_t(total);
    p.step = step;
    static const char *const names[] = {"comparing", "erasing", "writing", "checking"};
    log(std::string("Programming: ") + names[int(step)] + " " + std::to_string(total) + " bytes");
}

// The flash that a server offers, in the form that our own routines have.
std::vector<FlashAlgorithm> asAlgorithms(const std::vector<FlashServer::Region> &regions)
{
    std::vector<FlashAlgorithm> all;
    for (const auto &r : regions) {
        if (all.empty() || uint64_t(all.back().start) + all.back().size != r.start || uint64_t(all.back().size) + r.size > UINT32_MAX) {
            FlashAlgorithm a;
            a.start = r.start;
            all.push_back(a);
        }
        all.back().sectors.push_back({all.back().size, r.sector}); // banks can follow each other
        all.back().size += r.size;
    }
    return all;
}

// Writes whole sectors, also where they are empty: some servers keep the old contents of what they
// are not given.
void programByServer(FlashServer &server, const std::vector<Sector *> &changed, size_t bytes, ProgramProgress &progress)
{
    constexpr uint32_t kAtOnce = 0x10000; // so that it can be cancelled in between
    const bool erases = server.takesPlainWrites(); // by itself, where needed
    if (!erases)
        begin(progress, ProgramProgress::Step::Erase, bytes);
    try {
        for (size_t i = 0; i < changed.size() && !erases;) {
            check(progress);
            const uint32_t address = changed[i]->address;
            uint32_t size = changed[i++]->size;
            while (i < changed.size() && changed[i]->address == address + size && size + changed[i]->size <= kAtOnce)
                size += changed[i++]->size;
            server.eraseFlash(address, size);
            progress.done += size;
        }
        begin(progress, ProgramProgress::Step::Program, bytes);
        for (const Sector *s : changed)
            server.writeFlash(s->address, s->wanted, [&](size_t n) {
                progress.done += uint32_t(n);
                check(progress);
            });
    } catch (const ServerSilent &) {
        throw;
    } catch (const std::exception &) {
        try { // or it would add what comes next to this
            server.finishFlash();
        } catch (const std::exception &) {
        }
        throw;
    }
    server.finishFlash();
}

bool isRam(uint32_t a) { return a >= 0x20000000 && a < 0x40000000; }

} // namespace

FlashAlgorithm readFlashAlgorithm(std::span<const uint8_t> flm)
{
    const Elf elf(flm);
    FlashAlgorithm a;
    const auto functions = elf.functions();
    const auto need = [&](const char *name) {
        const auto it = functions.find(name);
        if (it == functions.end())
            throw std::runtime_error(std::string("the flash routines have no ") + name);
        return it->second & ~1u;
    };
    const auto all = elf.sections();
    if (elf.header.e_shstrndx >= all.size())
        throw std::runtime_error("the ELF is damaged");
    const uint32_t names = all[elf.header.e_shstrndx].sh_offset;
    std::optional<uint32_t> data;
    uint32_t descriptor = ~0u, end = 0;
    for (const auto &s : all) {
        const std::string name = elf.text(names + s.sh_name);
        if (name == "DevDscr") {
            descriptor = s.sh_offset;
            continue;
        }
        if (!(s.sh_flags & SHF_ALLOC) || s.sh_size == 0)
            continue;
        if (name == "PrgData" && !data)
            data = s.sh_addr;
        end = std::max(end, s.sh_addr + s.sh_size);
        if (end > 1 << 20)
            throw std::runtime_error("the flash routines are too large");
        a.code.resize(std::max<size_t>(a.code.size(), end));
        if (s.sh_type != SHT_NOBITS) {
            const auto bytes = elf.part(s.sh_offset, s.sh_size);
            std::copy(bytes.begin(), bytes.end(), a.code.begin() + s.sh_addr);
        }
    }
    if (descriptor == ~0u || a.code.empty())
        throw std::runtime_error("these are no flash routines");
    a.staticBase = data.value_or(end);
    a.riscv = elf.header.e_machine == EM_RISCV;
    a.init = need("Init");
    a.uninit = functions.contains("UnInit") ? need("UnInit") : ~0u;
    a.eraseSector = need("EraseSector");
    a.programPage = need("ProgramPage");
    if (functions.contains("MapFlash"))
        a.map = need("MapFlash");

    const auto d = elf.get<Device>(descriptor);
    a.name.assign(d.name, strnlen(d.name, sizeof d.name));
    a.start = d.start;
    a.size = d.size;
    a.pageSize = d.pageSize;
    a.programMs = d.programMs;
    a.eraseMs = d.eraseMs;
    a.empty = d.empty;
    for (size_t at = descriptor + sizeof(Device); a.sectors.size() < 512; at += 8) {
        const uint32_t size = elf.get<uint32_t>(at), offset = elf.get<uint32_t>(at + 4);
        if (size == ~0u)
            break;
        if (size == 0 || size > 1 << 28 || (a.sectors.empty() ? offset != 0 : offset <= a.sectors.back().offset))
            throw std::runtime_error("the flash routines have a strange list of sectors");
        a.sectors.push_back({offset, size});
    }
    if (a.sectors.empty() || a.pageSize == 0 || a.pageSize > 1 << 20)
        throw std::runtime_error("the flash routines do not describe the flash");
    return a;
}

ProgramImage readImage(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    const Bytes data((std::istreambuf_iterator<char>(file)), {});
    const Elf elf(data);
    ProgramImage image;
    image.entry = elf.header.e_entry & ~1u;
    image.riscv = elf.header.e_machine == EM_RISCV;
    // By section where possible: linkers may put the ELF's own headers in a segment.
    for (const auto &p : elf.loads()) {
        if (p.p_filesz == 0)
            continue;
        uint32_t from = p.p_offset, to = p.p_offset + p.p_filesz;
        uint32_t first = to, last = from;
        for (const auto &s : elf.sections())
            if ((s.sh_flags & SHF_ALLOC) && s.sh_type != SHT_NOBITS && s.sh_size && s.sh_offset >= from && s.sh_offset + s.sh_size <= to) {
                first = std::min(first, s.sh_offset);
                last = std::max(last, s.sh_offset + s.sh_size);
            }
        if (first < last)
            from = first, to = last;
        const auto bytes = elf.part(from, to - from);
        image.segments.push_back({p.p_paddr + (from - p.p_offset), Bytes(bytes.begin(), bytes.end())});
    }
    std::sort(image.segments.begin(), image.segments.end(), [](const auto &a, const auto &b) { return a.address < b.address; });
    if (image.segments.empty())
        throw std::runtime_error("there is nothing to load in this ELF");
    const auto functions = elf.functions();
    if (const auto it = functions.find("main"); it != functions.end())
        image.main = it->second & ~1u;
    if (const auto it = functions.find("app_main"); it != functions.end() && image.riscv == true) // ESP-IDF's
        image.main = it->second & ~1u;
    return image;
}

void clearInterrupts(Memory &memory)
{
    memory.write32(SYST_CSR, 0);
    for (uint32_t i = 0; i < 8; i++) {
        memory.write32(NVIC_ICER + 4 * i, ~0u);
        memory.write32(NVIC_ICPR + 4 * i, ~0u);
    }
    memory.write32(ICSR, 1u << 25 | 1u << 27); // SysTick and PendSV are not pending
    memory.write32(AIRCR, 0x05FA0002);         // no exception is active; only works while halted
}

ProgramResult programTarget(Memory &memory, RunControl &core, std::span<const FlashAlgorithm> algorithms, const ProgramImage &image,
                            AfterProgram after, ProgramProgress &progress)
{
    using Step = ProgramProgress::Step;
    ProgramResult result;
    if (core.number() > 0) // it is not there after a reset
        throw std::runtime_error("programs are written through core 0. Connect to that one for it");
    if (image.riscv && *image.riscv != core.riscv())
        throw OtherCores(core.riscv() ? "this program is for Arm cores, but the chip runs RISC-V ones" : "this program is for RISC-V cores, but the chip runs Arm ones");
    // Sort out where everything goes before touching anything.
    struct Region {
        const FlashAlgorithm *algorithm;
        std::map<uint32_t, Sector> sectors;
    };
    std::vector<Region> regions;
    FlashServer *const server = memory.flashServer();
    const auto offered = server ? asAlgorithms(server->flashRegions()) : std::vector<FlashAlgorithm>();
    for (const auto &a : offered) // these go first
        regions.push_back({&a, {}});
    for (const auto &a : algorithms)
        if (a.riscv == core.riscv())
            regions.push_back({&a, {}});
    // It knows the chip itself, so what we know only tells the sectors apart. Without that, any will do.
    const bool plain = offered.empty() && server && server->takesPlainWrites();
    FlashAlgorithm anywhere;
    if (plain) {
        anywhere.size = 0x20000000;
        anywhere.sectors = {{0, 0x1000}};
        regions.push_back({&anywhere, {}});
    }
    std::vector<const Segment *> ram;
    for (const Segment &s : image.segments) {
        result.bytes += uint32_t(s.data.size());
        const uint32_t last = s.address + uint32_t(s.data.size()) - 1;
        const auto r = std::find_if(regions.begin(), regions.end(), [&](const Region &x) {
            return s.address >= x.algorithm->start && last - x.algorithm->start < x.algorithm->size && last >= s.address;
        });
        if (r == regions.end()) {
            if (!memory.isRam(s.address) || !memory.isRam(last))
                throw std::runtime_error("the program has " + std::to_string(s.data.size()) + " bytes at " + hex(s.address) +
                                         (!server ? ", where this chip has no flash that could be programmed"
                                          : offered.empty() ? ", and this GDB server does not program flash. Start it with the name of the chip"
                                                            : ", where the GDB server knows no flash. Was it started for the right chip?"));
            ram.push_back(&s);
            continue;
        }
        for (uint64_t at = s.address; at <= last;) {
            Sector sector = sectorAt(*r->algorithm, uint32_t(at));
            at = uint64_t(sector.address) + sector.size;
            r->sectors.emplace(sector.address, std::move(sector));
        }
    }

    // Halt before the old program changes clocks and such, as the routines expect a fresh chip.
    const uint32_t vectors = image.segments.front().address;
    // What runs first is at the start of the flash. That can be a bootloader.
    const auto firstOf = [&](bool orThis) {
        std::vector<uint32_t> tables;
        for (const Region &r : regions)
            if (!r.sectors.empty())
                tables.push_back(r.algorithm->start);
        if (!tables.empty() && orThis)
            tables.push_back(vectors);
        for (const uint32_t table : tables) {
            try {
                const uint32_t stack = memory.read32(table), old = memory.read32(table + 4);
                if (isRam(stack) && (old & 1) && !isRam(old) && old < 0xE0000000)
                    return old & ~1u;
            } catch (const std::exception &) { // such as if it is erased
                memory.clearErrors();
            }
        }
        return 0u;
    };
    bool fresh = false; // it was reset, so it would start by itself
    const auto resetIfPossible = [&] {
        try {
            offered.empty() ? core.reset(true) : server->resetByServer();
            // Some servers say that they did it, but the core went on from where it was.
            fresh = offered.empty() || !core.entry() || core.pc() == core.entry();
        } catch (const std::exception &) { // NXP's server only does it after writing flash
            if (offered.empty())
                throw;
            fresh = false;
            core.halt();
        }
    };
    const auto holdStill = [&](bool reset) {
        core.halt();
        core.setEntry(0);
        if (const uint32_t first = core.riscv() ? 0 : firstOf(true))
            core.setEntry(first);
        if (reset)
            resetIfPossible();
        core.catchFaults(true);
    };
    // The old program may be resetting the chip again and again, which keeps us out at times.
    const auto giveUp = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (;;) {
        try {
            holdStill(true);
            break;
        } catch (const std::exception &) {
            if (std::chrono::steady_clock::now() > giveUp) {
                // With nothing valid in flash, some chips lock themselves at each reset. Being
                // let in is a reset too, so go on from there.
                if (!core.unlock())
                    throw;
                holdStill(false);
                break;
            }
        }
        check(progress);
        pauseFor(std::chrono::milliseconds(5));
        core.recover();
    }

    // After a reset the flash can be out of reach, or mapped as the old program wanted it.
    bool mapped = false;
    for (const Region &r : regions)
        if (r.algorithm->map && !r.sectors.empty() && !plain) {
            core.prepareFlash();
            Routines(memory, core, *r.algorithm).map();
            mapped = true;
        }

    const auto readAll = [&](const std::vector<std::pair<const Region *, Sector *>> &sectors) {
        size_t total = 0;
        for (const auto &[r, s] : sectors)
            total += s->size;
        if (total)
            begin(progress, Step::Compare, total);
        for (const auto &[r, s] : sectors) {
            check(progress);
            s->readable = true;
            try {
                s->now = memory.readBytes(s->address, s->size);
            } catch (const std::exception &) { // some flash cannot be read while it is erased
                memory.clearErrors();
                memory.check(); // throws if it is the connection that failed
                s->now.assign(s->size, r->algorithm->empty);
                s->readable = false;
            }
            progress.done += s->size;
        }
    };
    std::vector<std::pair<const Region *, Sector *>> toRead;
    for (Region &r : regions)
        for (auto &[address, s] : r.sectors) {
            uint64_t covered = 0;
            for (const Segment &segment : image.segments) {
                const uint64_t from = std::max(segment.address, address),
                               to = std::min(uint64_t(segment.address) + segment.data.size(), uint64_t(address) + s.size);
                covered += from < to ? to - from : 0;
            }
            // Such a server compares by itself. Then only what else is in the same sectors has to be known.
            if (plain && covered == s.size)
                s.readable = false, s.now.resize(s.size);
            else
                toRead.emplace_back(&r, &s);
        }
    readAll(toRead);
    for (Region &r : regions)
        for (auto &[address, s] : r.sectors)
            s.wanted = s.now;
    for (const Segment &segment : image.segments)
        for (Region &r : regions)
            for (auto &[address, s] : r.sectors) {
                const uint64_t from = std::max(segment.address, address),
                               to = std::min(uint64_t(segment.address) + segment.data.size(), uint64_t(address) + s.size);
                if (from < to)
                    std::copy_n(segment.data.begin() + ptrdiff_t(from - segment.address), to - from, s.wanted.begin() + ptrdiff_t(from - address));
            }

    bool checked = false; // all that is in flash
    for (Region &r : regions) {
        std::vector<Sector *> changed;
        result.sectors += uint32_t(r.sectors.size());
        for (auto &[address, s] : r.sectors)
            if (plain || !s.readable || s.now != s.wanted)
                changed.push_back(&s);
        if (changed.empty())
            continue;
        result.written += uint32_t(changed.size());
        size_t bytes = 0;
        for (const Sector *s : changed)
            bytes += s->size;
        const FlashAlgorithm &a = *r.algorithm;
        if (a.code.empty() || plain) {
            if (plain)
                log("Programming by writing to the flash through the GDB server, as SEGGER's takes that");
            try {
                programByServer(*server, changed, bytes, progress);
                if (!plain)
                    continue;
                if (const uint32_t first = firstOf(false)) // the server tells by this whether its reset worked
                    core.setEntry(first);
                resetIfPossible(); // it may put things off until then
                begin(progress, Step::Verify, bytes);
                const auto wrong = std::find_if(changed.begin(), changed.end(), [&](const Sector *s) {
                    progress.done += s->size;
                    return memory.readBytes(s->address, s->size) != s->wanted;
                });
                if (wrong == changed.end()) {
                    result.byServer = checked = true;
                    continue;
                }
                throw std::runtime_error("the GDB server took the program, but the flash at " + hex((*wrong)->address) + " does not hold it. Was it started with the name of the chip?");
            } catch (const ServerSilent &) { // our routines would get in its way
                throw;
            } catch (const std::exception &e) {
                if (a.code.empty() || progress.cancel)
                    throw;
                logProblem(std::string("That did not work: ") + e.what() + ". Trying our own routines");
                memory.clearErrors();
                resetIfPossible();
                if (plain) { // now it is up to us to find out what differs
                    std::vector<std::pair<const Region *, Sector *>> all;
                    for (Sector *s : changed)
                        all.emplace_back(&r, s);
                    readAll(all);
                    std::erase_if(changed, [](const Sector *s) { return s->readable && s->now == s->wanted; });
                    result.written = uint32_t(changed.size());
                    bytes = 0;
                    for (const Sector *s : changed)
                        bytes += s->size;
                }
            }
        }
        log("Programming with the routines for " + a.name + " in the RAM at " + hex(a.ramStart) + (server ? ", as the GDB server offers no flash there" : ""));
        Routines flash(memory, core, a);
        begin(progress, Step::Erase, bytes);
        flash.init(1);
        for (const Sector *s : changed) {
            check(progress);
            flash.erase(s->address);
            progress.done += s->size;
        }
        flash.uninit(1);
        begin(progress, Step::Program, bytes);
        flash.init(2);
        for (const Sector *s : changed)
            for (uint32_t at = 0; at < s->size; at += a.pageSize) {
                check(progress);
                const auto page = std::span(s->wanted).subspan(at, std::min(a.pageSize, s->size - at));
                if (std::any_of(page.begin(), page.end(), [&](uint8_t b) { return b != a.empty; }))
                    flash.program(s->address + at, page);
                progress.done += uint32_t(page.size());
            }
        flash.uninit(2);
    }
    const auto verify = [&](const Segment &s) {
        for (size_t at = 0; at < s.data.size(); at += 8192) {
            const size_t n = std::min<size_t>(8192, s.data.size() - at);
            const auto read = memory.readBytes(s.address + uint32_t(at), uint32_t(n));
            const auto [is, wanted] = std::mismatch(read.begin(), read.end(), s.data.begin() + ptrdiff_t(at));
            if (is != read.end())
                throw std::runtime_error("the memory at " + hex(s.address + uint32_t(at) + uint32_t(is - read.begin())) +
                                         " does not hold what was written to it");
            progress.done += uint32_t(n);
        }
    };
    const auto isInRam = [&](const Segment &s) { return std::find(ram.begin(), ram.end(), &s) != ram.end(); };
    if (mapped) { // it is out of reach again after the reset
        begin(progress, Step::Verify, result.bytes);
        for (const Segment &s : image.segments)
            if (!isInRam(s))
                verify(s);
    }
    // Without a bootloader these are the same. A server's reset ends at the first one.
    const uint32_t first = server ? firstOf(false) : 0;
    core.setEntry(first ? first : image.entry);
    if ((result.written > 0 || mapped) && !checked) // leave nothing behind of the routines
        resetIfPossible();
    if (ram.size() == image.segments.size() && fresh)
        core.prepareRam();
    for (const Segment *s : ram)
        memory.writeBytes(s->address, s->data);

    if (!mapped && !checked)
        begin(progress, Step::Verify, result.bytes);
    for (const Segment &s : image.segments)
        if ((!mapped && !checked) || isInRam(s))
            verify(s);

    if (after != AfterProgram::Halt)
        core.catchFaults(false);
    if (ram.size() < image.segments.size() && fresh) {
        // It starts by itself.
    } else if (core.riscv()) {
        const uint8_t status = uint8_t(RunControl::Csr::Mstatus); // no interrupts, as after a reset
        core.writeRegister(status, core.readRegister(status) & ~8u);
        core.writeRegister(RunControl::kRiscvPc, image.entry);
    } else { // nothing would start it after a reset, or there was none
        clearInterrupts(memory);
        memory.write32(VTOR, vectors);
        core.writeRegister(13, memory.read32(vectors));
        core.writeRegister(20, 0);
        core.writeRegister(16, 0x01000000);
        core.writeRegister(15, image.entry);
    }
    if (after == AfterProgram::Halt)
        return result;
    const uint32_t stop = image.main ? image.main : image.entry;
    if (after == AfterProgram::Run) {
        core.resume();
        return result;
    }
    if (core.pc() == (stop & ~1u))
        return result;
    core.setBreakpoint(stop);
    core.resume();
    constexpr uint32_t patience = 10; // a bootloader may have a lot to do first
    const auto end = Clock::now() + std::chrono::seconds(patience);
    while (core.state() != RunControl::State::Halted && Clock::now() < end && !progress.cancel)
        pauseFor(std::chrono::milliseconds(2));
    const bool there = core.state() == RunControl::State::Halted;
    core.clearBreakpoint(stop);
    if (!there) {
        result.mainAfter = patience;
        log("The program was written and runs, but did not get to main within " + std::to_string(patience) + " s");
    }
    return result;
}

} // namespace probe
