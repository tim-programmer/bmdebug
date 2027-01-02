#include "probe/faults.h"

#include "probe/memory.h"
#include "probe/run_control.h"

#include <cstdio>

namespace probe {
namespace {

constexpr uint32_t ICSR = 0xE000ED04, CFSR = 0xE000ED28, HFSR = 0xE000ED2C, MMFAR = 0xE000ED34, BFAR = 0xE000ED38,
                   SFSR = 0xE000EDE4;
constexpr uint32_t kMmfarValid = 1u << 7, kBfarValid = 1u << 15;

std::string at(uint32_t address)
{
    char text[16];
    std::snprintf(text, sizeof text, "0x%08x", address);
    return text;
}

} // namespace

void addFaultWords(std::vector<uint32_t> &words) { words.insert(words.end(), {ICSR, CFSR, HFSR, MMFAR, BFAR, SFSR}); }

std::optional<FaultRegisters> readFaults(const Snapshot &snapshot)
{
    FaultRegisters r;
    const auto read = [&](uint32_t address, uint32_t &value) {
        return snapshot.read(address, 4, reinterpret_cast<uint8_t *>(&value)) == Snapshot::Result::Ok;
    };
    if (!read(ICSR, r.icsr))
        return std::nullopt;
    // Smaller cores lack some of these.
    for (const auto &[address, value] : {std::pair(CFSR, &r.cfsr), {HFSR, &r.hfsr}, {MMFAR, &r.mmfar}, {BFAR, &r.bfar}, {SFSR, &r.sfsr}})
        if (!read(address, *value))
            *value = 0;
    return r;
}

bool inFaultHandler(const FaultRegisters &r)
{
    const uint32_t active = r.icsr & 0x1FF;
    return active >= 3 && active <= 7;
}

std::vector<FaultBit> faultBits(const std::string &name, uint32_t value)
{
    struct Known {
        const char *of;
        int bit;
        const char *name, *meaning;
    };
    static const Known all[] = {
        {"CFSR", 0, "IACCVIOL", "fetched an instruction from where no code can run"},
        {"CFSR", 1, "DACCVIOL", "read or wrote where that is forbidden"},
        {"CFSR", 3, "MUNSTKERR", "forbidden access while restoring registers after an exception"},
        {"CFSR", 4, "MSTKERR", "forbidden access while saving registers for an exception"},
        {"CFSR", 5, "MLSPERR", "forbidden access while saving the FPU's registers"},
        {"CFSR", 7, "MMARVALID", "MMFAR holds the address"},
        {"CFSR", 8, "IBUSERR", "bus error on fetching an instruction"},
        {"CFSR", 9, "PRECISERR", "bus error on a read or write, by the instruction at the saved PC"},
        {"CFSR", 10, "IMPRECISERR", "bus error on an earlier write, so the saved PC is some instructions behind it"},
        {"CFSR", 11, "UNSTKERR", "bus error while restoring registers after an exception"},
        {"CFSR", 12, "STKERR", "bus error while saving registers for an exception"},
        {"CFSR", 13, "LSPERR", "bus error while saving the FPU's registers"},
        {"CFSR", 15, "BFARVALID", "BFAR holds the address"},
        {"CFSR", 16, "UNDEFINSTR", "undefined instruction"},
        {"CFSR", 17, "INVSTATE", "tried to run code without the Thumb bit"},
        {"CFSR", 18, "INVPC", "invalid return from an exception"},
        {"CFSR", 19, "NOCP", "coprocessor or FPU that is switched off or absent"},
        {"CFSR", 20, "STKOF", "the stack went past its limit"},
        {"CFSR", 24, "UNALIGNED", "unaligned access"},
        {"CFSR", 25, "DIVBYZERO", "division by zero"},
        {"HFSR", 1, "VECTTBL", "could not read the vector table"},
        {"HFSR", 30, "FORCED", "another fault became a hard fault, see CFSR"},
        {"HFSR", 31, "DEBUGEVT", "debug event, such as bkpt, without a debugger"},
        {"SFSR", 0, "INVEP", "non-secure code called secure code at no entry point"},
        {"SFSR", 1, "INVIS", "wrong signature in the saved registers"},
        {"SFSR", 2, "INVER", "invalid return from an exception"},
        {"SFSR", 3, "AUVIOL", "non-secure code used a secure address"},
        {"SFSR", 4, "INVTRAN", "invalid jump from secure to non-secure code"},
        {"SFSR", 5, "LSPERR", "error while saving the FPU's registers"},
        {"SFSR", 6, "SFARVALID", "SFAR holds the address"},
        {"SFSR", 7, "LSERR", "error while restoring or saving the FPU's registers"},
    };
    std::vector<FaultBit> set;
    for (const auto &k : all)
        if (name == k.of && (value >> k.bit & 1))
            set.push_back({k.name, k.meaning});
    return set;
}

FaultReport readFaultReport(Memory &memory, RunControl &core)
{
    const auto read = [&](uint32_t address) -> std::optional<uint32_t> {
        try {
            return memory.read32(address);
        } catch (const std::exception &) { // a snapshot can lack some
            memory.clearErrors();
            return std::nullopt;
        }
    };
    FaultReport report;
    if (core.riscv()) {
        report.riscv = true;
        report.halted = core.state() == RunControl::State::Halted;
        if (!report.halted || core.reason() != RunControl::Reason::Fault)
            return report;
        using Csr = RunControl::Csr;
        FaultReport::RiscvFault f;
        f.cause = core.readRegister(uint8_t(Csr::Mcause)) & 0xFFF;
        f.value = core.readRegister(uint8_t(Csr::Mtval));
        f.status = core.readRegister(uint8_t(Csr::Mstatus));
        std::array<uint8_t, 33> numbers;
        for (uint8_t i = 0; i < numbers.size(); i++)
            numbers[i] = i;
        const auto values = core.readRegisters(numbers);
        std::copy(values.begin(), values.end(), f.registers.begin());
        report.pc = f.registers[32];
        if ((f.cause >= 4 && f.cause <= 7) || f.cause == 13 || f.cause == 15) {
            try {
                const uint32_t low = memory.readUnit(report.pc, 2);
                f.address = riscvAccess((low & 3) == 3 ? low | memory.readUnit(report.pc + 2, 2) << 16 : low, std::span(f.registers).first(32));
            } catch (const std::exception &) {
                memory.clearErrors();
            }
            if (f.value)
                f.address = f.value;
        }
        report.riscvFault = f;
        return report;
    }
    auto &r = report.registers;
    r.icsr = memory.read32(ICSR);
    const uint32_t part = read(0xE000ED00).value_or(0) >> 4 & 0xFFF;
    report.small = part == 0xC20 || part == 0xC60 || part == 0xC21 || part == 0xD20; // M0, M0+, M1, M23
    if (!report.small) {
        r.cfsr = read(CFSR).value_or(0);
        r.hfsr = read(HFSR).value_or(0);
        r.mmfar = read(MMFAR).value_or(0);
        r.bfar = read(BFAR).value_or(0);
        r.sfsr = read(SFSR).value_or(0);
        report.sfar = read(0xE000EDE8).value_or(0);
        report.afsr = read(0xE000ED3C).value_or(0);
    }
    const auto state = core.state();
    report.halted = state == RunControl::State::Halted;
    if (!report.halted)
        return report;
    report.lr = core.readRegister(14);
    report.pc = core.readRegister(15);
    report.msp = core.readRegister(17);
    report.psp = core.readRegister(18);
    const uint32_t active = r.icsr & 0x1FF;
    if (!active || report.lr >> 24 != 0xFF) // not in a handler, or it has used LR for something else
        return report;
    const bool process = report.lr & 4;
    if (!process) { // the handler uses the same stack, so only before its first instruction
        const auto vectors = read(0xE000ED08);
        const auto handler = vectors ? read(*vectors + 4 * active) : std::nullopt;
        if (!handler || (*handler & ~1u) != report.pc)
            return report;
    }
    if (r.cfsr & (1u << 4 | 1u << 12 | 1u << 20)) // it could not save them
        return report;
    uint32_t sp = process ? report.psp : report.msp;
    if (const auto first = read(sp); first && (*first & ~1u) == 0xFEFA125A) // TrustZone: more of them, before these
        sp += 40;
    FaultReport::Frame frame{};
    for (size_t i = 0; i < 8; i++)
        if (const auto w = read(sp + uint32_t(4 * i)))
            frame.words[i] = *w;
        else
            return report;
    frame.sp = sp + (report.lr & 16 ? 32 : 104) + (frame.words[7] >> 9 & 1) * 4; // with the FPU's, and aligned
    report.frame = frame;
    return report;
}

std::optional<uint32_t> riscvAccess(uint32_t i, std::span<const uint32_t> x)
{
    const auto bits = [&](int from, int count, int to) { return (i >> from & ((1u << count) - 1)) << to; };
    const uint32_t kind = i >> 13 & 7;
    switch (i & 3) {
    case 0: { // the short ones
        const uint32_t base = x[8 + (i >> 7 & 7)];
        if (kind == 2 || kind == 6)
            return base + (bits(10, 3, 3) | bits(6, 1, 2) | bits(5, 1, 6));
        if (kind == 4 && (i >> 10 & 7) < 4) // bytes and halfwords
            return base + (bits(5, 1, 1) | (i >> 10 & 1 ? 0 : bits(6, 1, 0)));
        return std::nullopt;
    }
    case 1: return std::nullopt;
    case 2:
        if (kind == 2)
            return x[2] + (bits(12, 1, 5) | bits(4, 3, 2) | bits(2, 2, 6));
        if (kind == 6)
            return x[2] + (bits(9, 4, 2) | bits(7, 2, 6));
        return std::nullopt;
    default: break;
    }
    const uint32_t base = x[i >> 15 & 31];
    switch (i & 0x7F) {
    case 0x03: return base + uint32_t(int32_t(i) >> 20);
    case 0x23: return base + (uint32_t(int32_t(i) >> 25) << 5 | (i >> 7 & 31));
    case 0x2F: return base; // atomic
    default: return std::nullopt;
    }
}

std::string riscvCause(uint32_t cause)
{
    static const char *const names[] = {"instruction address misaligned", "instruction access fault", "illegal instruction", "breakpoint", "load address misaligned", "load access fault",
                                        "store address misaligned", "store access fault", "call from user mode", "call from supervisor mode", "", "call from machine mode", "instruction page fault",
                                        "load page fault", "", "store page fault"};
    return cause < std::size(names) && *names[cause] ? names[cause] : "cause " + std::to_string(cause) + ", defined by the chip's maker";
}

std::string describeFault(const FaultReport::RiscvFault &f)
{
    const std::string where = f.address ? " " + at(*f.address) : " the address used";
    switch (f.cause) {
    case 0: return "jump to an address that is not aligned";
    case 1:
    case 12: return "jump to where no code can run";
    case 2: return "illegal instruction";
    case 4: return "unaligned read at" + where;
    case 6: return "unaligned write at" + where;
    case 5:
    case 13: return "nothing that can be read at" + where;
    case 7:
    case 15: return "nothing that can be written at" + where;
    default: return riscvCause(f.cause);
    }
}

std::string describeFault(const FaultRegisters &r)
{
    const auto bit = [&](int n) { return (r.cfsr >> n & 1) != 0; };
    // The most telling first, as one fault can lead to others.
    if (bit(20))
        return "stack overflow";
    if (bit(25))
        return "division by zero";
    if (bit(24))
        return "unaligned access";
    if (bit(16))
        return "undefined instruction";
    if (bit(17))
        return "jump to an address without the Thumb bit";
    if (bit(19))
        return "instruction for a coprocessor that is switched off, such as the FPU";
    if (bit(18))
        return "invalid return from an interrupt";
    if (bit(0) || bit(8))
        return "jump to where no code can run";
    if (bit(4) || bit(12))
        return "no room to save registers for an interrupt, probably a stack overflow";
    if (bit(3) || bit(11))
        return "could not restore registers after an interrupt, the stack may be damaged";
    if (bit(5) || bit(13))
        return "could not save the FPU's registers";
    if (bit(1))
        return "memory protection forbids access" + (r.cfsr & kMmfarValid ? " to " + at(r.mmfar) : "");
    if (bit(9))
        return "no memory" + (r.cfsr & kBfarValid ? " at " + at(r.bfar) : " at the address used");
    if (bit(10))
        return "a write failed shortly before, its address is not known";
    if (r.sfsr & 0x3F)
        return "access that TrustZone forbids";
    if (r.hfsr & 2)
        return "the vector table could not be read";
    if (r.hfsr >> 31)
        return "bkpt instruction without a debugger";
    return "unknown fault";
}

} // namespace probe
