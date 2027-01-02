#include "probe/core_file.h"
#include "probe/elf_format.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace probe {
namespace {

constexpr uint32_t CPUID = 0xE000ED00;
constexpr uint32_t kBlock = 4096, kLeast = 64;            // read at once, and when looking for what can be read
constexpr uint32_t kGap = 16;                            // blocks without memory until the rest is given up
constexpr uint32_t kMostAround = 2 << 20;                 // in each direction
constexpr const char *kOurs = "BMDEBUG";
constexpr uint32_t kOurNote = 1, kElfNote = 2, kRecordingNote = 3; // text, the number of a program followed by its copy, and `recording`
// Linux's struct elf_prstatus for ARM, which GDB expects for bare metal too.
constexpr size_t kStatusSize = 148, kStatusSignal = 12, kStatusPid = 24, kStatusRegisters = 72;
constexpr size_t kFpSize = 260;
constexpr size_t kRiscvStatusSize = 204; // the same for RISC-V: the program counter, and then X1 to X31
constexpr uint8_t kPc = RunControl::kRiscvPc;

// Reads a target in aligned blocks, each of them once.
class Reader {
public:
    Reader(Memory &memory, CaptureProgress &progress) : m_memory(memory), m_progress(progress) { }

    // Returns whether any of the block could be read.
    bool block(uint32_t address)
    {
        const auto [it, fresh] = m_blocks.try_emplace(address);
        // Next to a block that is not there, look briefly before trying every part of it.
        if (fresh && (!m_missed || readable(address) || readable(address + kBlock / 2))) {
            read(address, kBlock, it->second);
            m_missed = it->second.empty();
        }
        return !it->second.empty();
    }
    // From both ends: linkers can make one segment of parts that are far from each other.
    void segment(uint32_t address, uint32_t size)
    {
        if (!size)
            return;
        const uint64_t first = address / kBlock, last = (uint64_t(address) + size - 1) / kBlock;
        uint32_t gap = 0;
        uint64_t b = first;
        for (; b <= last && gap < kGap; b++)
            gap = block(uint32_t(b * kBlock)) ? 0 : gap + 1;
        gap = 0;
        for (uint64_t e = last; e >= b && gap < kGap; e--)
            gap = block(uint32_t(e * kBlock)) ? 0 : gap + 1;
    }
    void around(uint32_t address)
    {
        const uint32_t start = address & ~(kBlock - 1);
        if (!block(start))
            return;
        for (uint32_t a = start + kBlock; m_memory.isRam(a) && a - start <= kMostAround && block(a); a += kBlock) { }
        for (uint32_t a = start; m_memory.isRam(a - kBlock) && start - a < kMostAround && block(a - kBlock); a -= kBlock) { }
    }
    // Registers, one by one if need be.
    void words(uint32_t address, uint32_t count)
    {
        const Memory::Op all{address, count};
        std::vector<Segment> parts;
        const auto add = [&](uint32_t at, const std::vector<uint32_t> &values) {
            const auto *p = reinterpret_cast<const uint8_t *>(values.data());
            parts.push_back({at, Bytes(p, p + 4 * values.size())});
        };
        try {
            add(address, m_memory.batch({&all, 1}));
        } catch (const BusStuck &) {
            throw;
        } catch (const std::exception &) {
            recover();
            for (uint32_t i = 0; i < count; i++) {
                try {
                    add(address + 4 * i, {m_memory.read32(address + 4 * i)});
                } catch (const std::exception &) {
                    recover();
                }
            }
        }
        std::move(parts.begin(), parts.end(), std::back_inserter(m_words));
    }

    std::vector<Segment> take()
    {
        std::vector<Segment> all;
        for (auto &[address, parts] : m_blocks)
            std::move(parts.begin(), parts.end(), std::back_inserter(all));
        std::move(m_words.begin(), m_words.end(), std::back_inserter(all));
        std::vector<Segment> joined;
        for (auto &s : all) {
            if (!joined.empty() && joined.back().address + joined.back().data.size() == s.address)
                joined.back().data.insert(joined.back().data.end(), s.data.begin(), s.data.end());
            else
                joined.push_back(std::move(s));
        }
        return joined;
    }

private:
    void recover()
    {
        m_memory.clearErrors();
        m_memory.check(); // throws if it is the connection that failed
    }
    bool readable(uint32_t address)
    {
        if (m_progress.cancel)
            throw std::runtime_error("cancelled");
        try {
            m_memory.read32(address);
            return true;
        } catch (const BusStuck &) {
            throw;
        } catch (const std::exception &) {
            recover();
            return false;
        }
    }
    void read(uint32_t address, uint32_t size, std::vector<Segment> &parts)
    {
        if (m_progress.cancel)
            throw std::runtime_error("cancelled");
        try {
            parts.push_back({address, m_memory.readBytes(address, size)});
            m_progress.bytes += size;
            return;
        } catch (const BusStuck &) {
            throw;
        } catch (const std::exception &) {
            recover();
        }
        if (size > kLeast) {
            read(address, size / 2, parts);
            read(address + size / 2, size / 2, parts);
        }
    }

    Memory &m_memory;
    CaptureProgress &m_progress;
    bool m_missed = false;
    std::map<uint32_t, std::vector<Segment>> m_blocks;
    std::vector<Segment> m_words; // above all blocks
};

template <typename T> void put(Bytes &out, size_t at, const T &value)
{
    std::memcpy(&out[at], &value, sizeof value);
}

void addNote(Bytes &out, const std::string &name, uint32_t type, const Bytes &data)
{
    const Elf32_Nhdr header{uint32_t(name.size() + 1), uint32_t(data.size()), type};
    const auto *h = reinterpret_cast<const uint8_t *>(&header);
    out.insert(out.end(), h, h + sizeof header);
    out.insert(out.end(), name.begin(), name.end());
    out.resize((out.size() + 1 + 3) & ~size_t(3));
    out.insert(out.end(), data.begin(), data.end());
    out.resize((out.size() + 3) & ~size_t(3));
}

std::string line(std::string text) // so that it stays one
{
    std::replace_if(text.begin(), text.end(), [](char c) { return c == '\n' || c == '\r'; }, ' ');
    return text;
}

[[noreturn]] void refuse() { throw std::runtime_error("this is a snapshot, so nothing can run or be changed"); }

class FileMemory final : public Memory {
public:
    explicit FileMemory(std::vector<Segment> segments) : m_segments(std::move(segments)) { }

    std::vector<uint32_t> batch(std::span<const Op> ops) override
    {
        std::vector<uint32_t> values;
        for (const Op &op : ops) {
            if (op.write)
                refuse();
            for (uint32_t i = 0; i < op.words; i++) {
                const uint32_t address = op.address + 4 * i;
                uint32_t value = 0;
                // This one is read to see if the connection works. Not every file has it.
                if (!copy(address, 4, reinterpret_cast<uint8_t *>(&value)) && address != CPUID)
                    missing(address);
                values.push_back(value);
            }
        }
        return values;
    }
    void repeat(std::span<const uint32_t>, const std::function<bool(std::span<const uint32_t>)> &, bool, Errands *) override { refuse(); }
    Bytes readBytes(uint32_t address, uint32_t size) override
    {
        Bytes data(size);
        if (!copy(address, size, data.data()))
            missing(address);
        return data;
    }
    void writeBytes(uint32_t, std::span<const uint8_t>) override { refuse(); }
    void write32(uint32_t, uint32_t) override { refuse(); }

private:
    [[noreturn]] static void missing(uint32_t address)
    {
        char text[60];
        std::snprintf(text, sizeof text, "the snapshot does not hold 0x%08x", address);
        throw std::runtime_error(text);
    }
    bool copy(uint32_t address, uint32_t size, uint8_t *out) const
    {
        auto it = std::upper_bound(m_segments.begin(), m_segments.end(), address, [](uint32_t a, const Segment &s) { return a < s.address; });
        if (it == m_segments.begin())
            return size == 0;
        --it;
        const size_t offset = address - it->address;
        if (offset > it->data.size() || size > it->data.size() - offset)
            return false;
        std::copy_n(it->data.begin() + ptrdiff_t(offset), size, out);
        return true;
    }

    std::vector<Segment> m_segments;
};

class FileCore final : public RunControl {
public:
    FileCore(bool riscv, std::map<uint8_t, uint32_t> registers, Reason reason, uint32_t address)
        : m_riscv(riscv), m_registers(std::move(registers)), m_reason(reason), m_address(address) { }

    bool riscv() const override { return m_riscv; }
    State state() override { return State::Halted; }
    Reason reason(uint32_t *address) override
    {
        if (address)
            *address = m_address;
        return m_reason;
    }
    void halt() override { }
    void resume() override { refuse(); }
    void step() override { refuse(); }
    void reset(bool) override { refuse(); }
    uint32_t readRegister(uint8_t number) override
    {
        const auto it = m_registers.find(number);
        return it != m_registers.end() ? it->second : 0;
    }
    void writeRegister(uint8_t, uint32_t) override { refuse(); }
    bool hasFpu() override { return m_registers.contains(64); }
    void setBreakpoint(uint32_t) override { refuse(); }
    void clearBreakpoint(uint32_t) override { }
    void setWatchpoint(uint32_t, uint32_t, Access) override { refuse(); }
    void clearWatchpoint(uint32_t, uint32_t, Access) override { }
    void catchFaults(bool) override { }
    void leaveHalted() override { }
    void detach() override { }

private:
    bool m_riscv;
    std::map<uint8_t, uint32_t> m_registers;
    Reason m_reason;
    uint32_t m_address;
};

class FileConnection final : public Connection {
public:
    FileConnection(CoreFile file, std::string name)
        : m_name(std::move(name)), m_memory(std::move(file.memory)), m_core(file.riscv, std::move(file.registers), file.reason, file.reasonAddress) { }
    std::string name() const override { return m_name; }
    Memory &memory() override { return m_memory; }
    RunControl &core() override { return m_core; }
    bool liveReads() const override { return false; }
    bool recorded() const override { return true; }

private:
    std::string m_name;
    FileMemory m_memory;
    FileCore m_core;
};

} // namespace

CoreFile capture(Memory &memory, RunControl &core, std::span<const Program::Segment> segments, CaptureProgress &progress)
{
    if (core.state() != RunControl::State::Halted)
        throw std::runtime_error("the core has to be halted for a snapshot");
    CoreFile file;
    file.riscv = core.riscv();
    file.reason = core.reason(&file.reasonAddress);
    std::vector<uint8_t> numbers;
    for (uint8_t i = 0; i <= (file.riscv ? uint8_t(RunControl::Csr::Mscratch) : 18); i++)
        numbers.push_back(i);
    if (!file.riscv)
        numbers.push_back(20);
    if (!file.riscv && core.hasFpu()) {
        numbers.push_back(33);
        for (uint8_t i = 64; i < 96; i++)
            numbers.push_back(i);
    }
    const auto values = core.readRegisters(numbers);
    for (size_t i = 0; i < numbers.size(); i++)
        file.registers[numbers[i]] = values.at(i);

    Reader reader(memory, progress);
    // Those of the core, all without side effects: SysTick, interrupts, SCB, MPU, SAU, FPU.
    for (const auto &[address, count] : {std::pair(0xE000E010u, 4u), {0xE000E100u, 16u}, {0xE000E200u, 16u}, {0xE000E300u, 16u},
                                         {0xE000E400u, 124u}, {0xE000ED00u, 60u}, {0xE000EF34u, 3u}})
        if (!file.riscv)
            reader.words(address, count);
    for (const auto &s : segments)
        reader.segment(s.address, s.size);
    for (const auto &s : segments)
        if (s.writable && memory.isRam(s.address))
            reader.around(s.address);
    for (const uint8_t pointer : file.riscv ? std::vector<uint8_t>{2} : std::vector<uint8_t>{17, 18})
        if (const uint32_t sp = file.registers[pointer]; memory.isRam(sp - 4))
            reader.around(sp - 4); // they point behind what is in use
    file.memory = reader.take();
    return file;
}

size_t captureRegisters(Memory &memory, std::span<const RegisterGroup> groups, CoreFile &file, CaptureProgress &progress)
{
    std::map<uint32_t, uint8_t> bytes; // peripherals can share registers, also at different sizes
    const auto held = [&](uint32_t address) {
        return bytes.contains(address) || std::any_of(file.memory.begin(), file.memory.end(), [&](const Segment &s) {
            return address >= s.address && address - s.address < s.data.size();
        });
    };
    const auto keep = [&](uint32_t address, uint32_t size, uint32_t value) {
        for (uint32_t i = 0; i < size; i++)
            if (!held(address + i))
                bytes[address + i] = uint8_t(value >> (8 * i));
        progress.bytes += size;
    };
    const auto finish = [&] {
        for (const auto &[address, value] : bytes) {
            if (file.memory.empty() || uint64_t(file.memory.back().address) + file.memory.back().data.size() != address || address == 0 || !bytes.contains(address - 1))
                file.memory.push_back({address, {}});
            file.memory.back().data.push_back(value);
        }
        std::sort(file.memory.begin(), file.memory.end(), [](const Segment &a, const Segment &b) { return a.address < b.address; });
        progress.group = -1;
    };
    size_t failed = 0;
    const auto one = [&](uint32_t address, uint32_t size) {
        try {
            keep(address, size, memory.readUnit(address, size));
        } catch (const BusStuck &) {
            throw;
        } catch (const std::exception &) {
            memory.clearErrors();
            memory.check(); // throws if it is the connection that failed
            failed++;
        }
    };
    constexpr size_t kAtOnce = 32;
    try {
        for (size_t g = 0; g < groups.size(); g++) {
            progress.group = int(g);
            std::vector<Memory::Op> words;
            const auto flush = [&] {
                if (progress.cancel)
                    throw std::runtime_error("cancelled");
                if (words.empty())
                    return;
                std::vector<uint32_t> values;
                try {
                    values = memory.batch(words);
                } catch (const BusStuck &) {
                    throw;
                } catch (const std::exception &) {
                    memory.clearErrors();
                }
                for (size_t i = 0; i < words.size(); i++)
                    values.empty() ? one(words[i].address, 4) : keep(words[i].address, 4, values.at(i));
                words.clear();
            };
            for (const auto &[address, size] : groups[g].registers) {
                if (size == 4)
                    words.push_back({address});
                if (words.size() == kAtOnce)
                    flush();
            }
            flush();
            for (const auto &[address, size] : groups[g].registers)
                if (size < 4)
                    one(address, size);
        }
    } catch (const BusStuck &) {
        const int at = progress.group;
        finish();
        progress.group = at; // which it was
        throw;
    }
    finish();
    return failed;
}

Bytes writeCoreFile(const CoreFile &core)
{
    const auto reg = [&](uint8_t number) {
        const auto it = core.registers.find(number);
        return it != core.registers.end() ? it->second : 0;
    };
    Bytes notes, status(core.riscv ? kRiscvStatusSize : kStatusSize);
    using Reason = RunControl::Reason;
    put(status, kStatusSignal, uint16_t(core.reason == Reason::Fault ? 11 : core.reason == Reason::Request ? 2 : 5));
    put(status, kStatusPid, uint32_t(1));
    for (uint8_t i = 0; i < (core.riscv ? 32 : 17); i++)
        put(status, kStatusRegisters + 4 * i, reg(core.riscv && i == 0 ? kPc : i));
    addNote(notes, "CORE", NT_PRSTATUS, status);
    if (!core.riscv && core.registers.contains(64)) {
        Bytes fp(kFpSize);
        for (uint8_t i = 0; i < 32; i++)
            put(fp, 4 * i, reg(uint8_t(64 + i)));
        put(fp, 256, reg(33));
        addNote(notes, "LINUX", NT_ARM_VFP, fp);
    }
    std::ostringstream text;
    text << "taken " << line(core.taken) << "\nconnection " << line(core.connection) << "\nreason " << int(core.reason) << ' ' << core.reasonAddress << '\n';
    for (const auto &[number, value] : core.registers)
        text << "register " << int(number) << ' ' << value << '\n';
    for (const auto &p : core.programs)
        text << "program " << (p.hash.empty() ? "-" : p.hash) << ' ' << line(p.path) << "\nbuilt " << p.built << '\n';
    for (const uint32_t t : core.tasks)
        text << "task " << t << '\n';
    const std::string ours = text.str();
    addNote(notes, kOurs, kOurNote, Bytes(ours.begin(), ours.end()));
    for (uint32_t i = 0; i < core.programs.size(); i++)
        if (const Bytes &copy = core.programs[i].copy; !copy.empty()) {
            Bytes data(4);
            put(data, 0, i);
            data.insert(data.end(), copy.begin(), copy.end());
            addNote(notes, kOurs, kElfNote, data);
        }
    if (!core.recording.empty())
        addNote(notes, kOurs, kRecordingNote, core.recording);

    const size_t count = core.memory.size() + 1;
    if (count >= PN_XNUM)
        throw std::runtime_error("the memory is in too many pieces");
    size_t offset = sizeof(Elf32_Ehdr) + count * sizeof(Elf32_Phdr);
    Bytes out(offset);
    Elf32_Ehdr header{};
    std::memcpy(header.e_ident, ELFMAG, SELFMAG);
    header.e_ident[EI_CLASS] = ELFCLASS32;
    header.e_ident[EI_DATA] = ELFDATA2LSB;
    header.e_ident[EI_VERSION] = EV_CURRENT;
    header.e_type = ET_CORE;
    header.e_machine = core.riscv ? EM_RISCV : EM_ARM;
    header.e_version = EV_CURRENT;
    header.e_phoff = header.e_ehsize = sizeof(Elf32_Ehdr);
    header.e_flags = core.riscv ? 1 : EF_ARM_EABI_VER5; // with compressed instructions
    header.e_phentsize = sizeof(Elf32_Phdr);
    header.e_phnum = uint16_t(count);
    put(out, 0, header);
    auto add = [&, at = sizeof(Elf32_Ehdr)](uint32_t type, uint32_t address, const Bytes &data) mutable {
        const auto size = uint32_t(data.size());
        const Elf32_Phdr p{type, uint32_t(out.size()), address, address, size, type == PT_LOAD ? size : 0, uint32_t(type == PT_LOAD ? PF_R | PF_W | PF_X : 0), 4};
        put(out, at, p);
        at += sizeof p;
        out.insert(out.end(), data.begin(), data.end());
        out.resize((out.size() + 3) & ~size_t(3));
    };
    add(PT_NOTE, 0, notes);
    for (const auto &s : core.memory)
        add(PT_LOAD, s.address, s.data);
    return out;
}

namespace {

void readOurs(CoreFile &core, const std::string &text)
{
    std::istringstream lines(text);
    core.registers.clear();
    for (std::string whole; std::getline(lines, whole);) {
        std::istringstream words(whole);
        std::string kind;
        std::getline(words, kind, ' ');
        const auto rest = [&] {
            std::string s;
            std::getline(words, s);
            return s;
        };
        uint32_t a = 0, b = 0;
        if (kind == "taken") {
            core.taken = rest();
        } else if (kind == "connection") {
            core.connection = rest();
        } else if (kind == "reason" && words >> a >> b && a <= uint32_t(RunControl::Reason::Reset)) {
            core.reason = RunControl::Reason(a);
            core.reasonAddress = b;
        } else if (kind == "register" && words >> a >> b && a < 128) {
            core.registers[uint8_t(a)] = b;
        } else if (kind == "task" && words >> a) {
            core.tasks.push_back(a);
        } else if (kind == "program") {
            CoreFile::Elf p;
            std::getline(words, p.hash, ' ');
            p.path = rest();
            if (p.hash == "-")
                p.hash.clear();
            core.programs.push_back(p);
        } else if (int64_t time = 0; kind == "built" && !core.programs.empty() && words >> time) {
            core.programs.back().built = time;
        }
    }
}

Elf32_Ehdr readHeader(std::istream &file)
{
    Elf32_Ehdr header{};
    file.read(reinterpret_cast<char *>(&header), sizeof header);
    if (!file || std::memcmp(header.e_ident, ELFMAG, SELFMAG) != 0 || header.e_ident[EI_CLASS] != ELFCLASS32 ||
        header.e_ident[EI_DATA] != ELFDATA2LSB || header.e_type != ET_CORE || (header.e_machine != EM_ARM && header.e_machine != EM_RISCV))
        throw std::runtime_error("this is not a snapshot of an Arm or RISC-V target");
    return header;
}

} // namespace

bool isCoreFile(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    try {
        readHeader(file);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

CoreFile readCoreFile(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("cannot read " + path);
    const Elf32_Ehdr header = readHeader(file);
    file.seekg(0);
    const Bytes data((std::istreambuf_iterator<char>(file)), {});
    const auto part = [&](size_t offset, size_t size) {
        if (offset > data.size() || size > data.size() - offset)
            throw std::runtime_error("the snapshot is damaged or not complete");
        return std::span(data).subspan(offset, size);
    };
    const auto get = [&]<typename T>(size_t offset, T &value) { std::memcpy(&value, part(offset, sizeof value).data(), sizeof value); };

    CoreFile core;
    core.riscv = header.e_machine == EM_RISCV;
    std::optional<std::string> ours;
    std::map<uint32_t, Bytes> copies;
    bool status = false;
    for (size_t i = 0; i < header.e_phnum; i++) {
        Elf32_Phdr p;
        get(header.e_phoff + i * sizeof p, p);
        const auto bytes = part(p.p_offset, p.p_filesz);
        if (p.p_type == PT_LOAD && p.p_filesz) {
            core.memory.push_back({p.p_vaddr, Bytes(bytes.begin(), bytes.end())});
        } else if (p.p_type == PT_NOTE) {
            const auto round = [](size_t n) { return (n + 3) & ~size_t(3); };
            for (size_t at = p.p_offset; at + sizeof(Elf32_Nhdr) <= p.p_offset + size_t(p.p_filesz);) {
                Elf32_Nhdr n;
                get(at, n);
                at += sizeof n;
                const auto name = part(at, n.n_namesz);
                at += round(n.n_namesz);
                const auto content = part(at, n.n_descsz);
                at += round(n.n_descsz);
                const std::string owner(name.begin(), std::find(name.begin(), name.end(), 0));
                const auto word = [&](size_t offset) {
                    uint32_t v;
                    std::memcpy(&v, &content[offset], 4);
                    return v;
                };
                if (n.n_type == NT_PRSTATUS && n.n_descsz == (core.riscv ? kRiscvStatusSize : kStatusSize) && !std::exchange(status, true)) {
                    for (uint8_t r = 0; r < (core.riscv ? 32 : 17); r++)
                        core.registers[core.riscv && r == 0 ? kPc : r] = word(kStatusRegisters + 4 * r);
                    if (!core.riscv)
                        core.registers[17] = core.registers[18] = core.registers[13]; // which of them it is, nobody noted
                    if ((word(kStatusSignal) & 0xFFFF) == 11)
                        core.reason = RunControl::Reason::Fault;
                } else if (!core.riscv && n.n_type == NT_ARM_VFP && n.n_descsz == kFpSize) {
                    for (uint8_t r = 0; r < 32; r++)
                        core.registers[uint8_t(64 + r)] = word(4 * r);
                    core.registers[33] = word(256);
                } else if (n.n_type == kOurNote && owner == kOurs) {
                    ours = std::string(content.begin(), content.end());
                } else if (n.n_type == kElfNote && owner == kOurs && n.n_descsz > 4) {
                    copies[word(0)] = Bytes(content.begin() + 4, content.end());
                } else if (n.n_type == kRecordingNote && owner == kOurs) {
                    core.recording = Bytes(content.begin(), content.end());
                }
            }
        }
    }
    if (ours)
        readOurs(core, *ours);
    for (auto &[i, copy] : copies)
        if (i < core.programs.size())
            core.programs[i].copy = std::move(copy);
    if (!core.registers.contains(core.riscv ? kPc : 15) || core.memory.empty())
        throw std::runtime_error("there are no registers or no memory in it");

    // Others may write them in any order, and sections that touch or overlap.
    std::stable_sort(core.memory.begin(), core.memory.end(), [](const auto &a, const auto &b) { return a.address < b.address; });
    std::vector<Segment> joined;
    for (auto &s : core.memory) {
        if (uint64_t(s.address) + s.data.size() > uint64_t(1) << 32)
            throw std::runtime_error("the snapshot is damaged or not complete");
        const uint64_t end = joined.empty() ? 0 : uint64_t(joined.back().address) + joined.back().data.size();
        if (joined.empty() || end < s.address)
            joined.push_back(std::move(s));
        else if (const size_t known = size_t(end - s.address); known < s.data.size())
            joined.back().data.insert(joined.back().data.end(), s.data.begin() + ptrdiff_t(known), s.data.end());
    }
    core.memory = std::move(joined);
    return core;
}

std::unique_ptr<Connection> openCoreFile(const std::string &path)
{
    CoreFile file = readCoreFile(path);
    std::string name = "Snapshot " + path.substr(path.find_last_of('/') + 1);
    if (!file.taken.empty())
        name += " of " + file.taken;
    return std::make_unique<FileConnection>(std::move(file), std::move(name));
}

} // namespace probe
