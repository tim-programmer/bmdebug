#include "probe/swo.h"
#include "probe/jlink.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>

namespace probe {
namespace {

constexpr uint32_t DEMCR = 0xE000EDFC, CPUID = 0xE000ED00, DWT_CTRL = 0xE0001000;
constexpr uint32_t ITM_TER = 0xE0000E00, ITM_TPR = 0xE0000E40, ITM_TCR = 0xE0000E80, ITM_LAR = 0xE0000FB0;
constexpr uint32_t TPIU_CSPSR = 0xE0040004, TPIU_ACPR = 0xE0040010, TPIU_SPPR = 0xE00400F0, TPIU_FFCR = 0xE0040304;
constexpr uint32_t kIntervals = 4;
constexpr uint32_t kSamples = 1u << 12, kInterrupts = 1u << 16, kDwtBits = kSamples | kInterrupts | 0xFFEu; // all that is ours of DWT_CTRL

// Commands 0x17 to 0x1C of CMSIS-DAP.
class DapSwo final : public SwoPort {
public:
    explicit DapSwo(DapLink &link) : m_link(link) { }
    ~DapSwo() override
    {
        try {
            stop();
        } catch (const std::exception &) { } // it may be gone
    }

    uint32_t start(uint32_t baud) override
    {
        stop(); // or it refuses the rest
        const uint8_t transport[] = {0x17, 1}, mode[] = {0x18, 1}, on[] = {0x1A, 1}; // by command, as a UART
        const uint8_t speed[] = {0x19, uint8_t(baud), uint8_t(baud >> 8), uint8_t(baud >> 16), uint8_t(baud >> 24)};
        m_link.commandOk(transport);
        m_link.commandOk(mode);
        const Bytes reply = m_link.command(speed);
        const uint32_t actual = reply.size() < 5 ? 0 : uint32_t(reply[1] | reply[2] << 8 | reply[3] << 16) | uint32_t(reply[4]) << 24;
        if (!actual)
            throw std::runtime_error("the probe cannot receive SWO at " + std::to_string(baud) + " baud");
        m_room = 0;
        const uint8_t size[] = {0x00, 0xFD}; // of its buffer, if it tells
        if (const Bytes r = m_link.command(size); r.size() >= 6 && r[1] == 4)
            m_room = r[2] | r[3] << 8 | r[4] << 16 | size_t(r[5]) << 24;
        // It takes in blocks of some bytes, so it stops a little earlier: the MCU-Link up to 37 bytes, of 4096.
        m_room = m_room > 512 ? m_room - 128 : 0;
        m_link.commandOk(on);
        m_on = true;
        m_lost = false;
        m_read = Clock::now();
        // Not in less time than this can it have become full.
        m_fills = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(0.9 * double(m_room) * 10 / actual));
        return actual;
    }
    void stop() override
    {
        m_on = false;
        const uint8_t off[] = {0x1A, 0};
        m_link.command(off);
    }
    Data read() override
    {
        Data data;
        if (!m_on)
            return data;
        bool told = false;
        const bool late = m_room && Clock::now() - m_read >= m_fills;
        const size_t most = std::min<size_t>(m_link.packetSize() - 4, 0xFFFF);
        const Bytes request{0x1C, uint8_t(most), uint8_t(most >> 8)};
        // As many at once as it took the last time, and never forever.
        for (int round = 0; round < 16; round++) {
            const std::vector<Bytes> requests(std::min(m_wanted, m_link.packetCount()), request);
            bool full = false;
            size_t used = 0;
            for (const Bytes &r : m_link.commands(requests)) {
                if (r.size() < 4)
                    throw std::runtime_error("unexpected reply to CMSIS-DAP command 28");
                const size_t n = std::min<size_t>(r[2] | r[3] << 8, r.size() - 4);
                told = told || (r[1] & 0xC0); // a bad byte, or its buffer was full
                data.bytes.insert(data.bytes.end(), r.begin() + 4, r.begin() + 4 + std::ptrdiff_t(n));
                used += n > 0;
                full = n == most;
            }
            m_wanted = std::max<size_t>(1, full ? m_wanted * 2 : used);
            if (!full)
                break;
        }
        // Once its buffer is full, a probe drops the rest, and may not say so. What came first is whole.
        // What came after that can have more holes, as it was still nearly full.
        data.lost = std::exchange(m_lost, false);
        if (late && data.bytes.size() >= m_room) {
            data.bytes.resize(m_room);
            m_lost = true;
        } else if (told) { // nobody knows where
            data.bytes.clear();
            m_lost = true;
        }
        m_read = Clock::now();
        return data;
    }

private:
    DapLink &m_link;
    using Clock = std::chrono::steady_clock;
    bool m_on = false;
    size_t m_wanted = 1, m_room = 0; // the latter: bytes that surely fit into its buffer, or 0
    Clock::time_point m_read; // the last time
    Clock::duration m_fills{};
    bool m_lost = false; // to be told with the next bytes
};


std::optional<uint32_t> tryRead(Memory &m, uint32_t address)
{
    try {
        return m.read32(address);
    } catch (const std::exception &) {
        m.clearErrors();
        return std::nullopt;
    }
}

struct Chip {
    std::string name;
    double traceHz = 0;
};
// Routes the clock and the pin on the chips whose way of doing that is known.
Chip prepare(Memory &m, double coreHz)
{
    const uint32_t part = m.read32(CPUID) >> 4 & 0xFFF;
    if (part == 0xD21) {
        // SYSCON's DIEID. The pin has its SWO function from reset.
        if (const auto die = tryRead(m, 0x40000FFC); die && (*die >> 8 & 0xFFFFF) == 0x5209) {
            constexpr uint32_t TRACECLKSEL = 0x40000268, TRACECLKDIV = 0x40000308;
            uint32_t divider = m.read32(TRACECLKDIV);
            if (m.read32(TRACECLKSEL) != 0 || (divider & 0xE0000000)) {
                m.write32(TRACECLKSEL, 0);
                m.write32(TRACECLKDIV, divider = 2); // as NXP's pack does
            }
            const uint32_t bus = m.read32(0x40000380) & 0xFF; // AHBCLKDIV
            return {"MCX N", coreHz * (bus + 1) / ((divider & 0xFF) + 1)};
        }
    }
    // FICR's part number: 0x00054B15 and the like for the older ones, 0x054BC20A for an nRF54LM20A.
    if (const auto chip = part == 0xD21 ? tryRead(m, 0x00FFC31C) : std::nullopt; chip && (*chip >> 8 == 0x54B || *chip >> 12 == 0x54BC)) {
        constexpr uint32_t TAD_ENABLE = 0x50053500, TRACEPORTSPEED = 0x50053518, P2_PIN_CNF7 = 0x5005049C;
        m.write32(TAD_ENABLE, 1);
        m.write32(P2_PIN_CNF7, 1u | 3u << 8 | 3u << 10); // an output with an extra strong drive
        m.write32(TRACEPORTSPEED, 1);                     // half the core's clock
        return {"nRF54L, on P2.07", coreHz / 2};
    }
    if (part == 0xC24) {
        if (const auto chip = tryRead(m, 0x10000100); chip && *chip == 0x52840) { // FICR
            constexpr uint32_t TRACECONFIG = 0x4000055C, P1_PIN_CNF0 = 0x50000A00;
            m.write32(TRACECONFIG, 1u << 16); // serial, from 32 MHz
            m.write32(P1_PIN_CNF0, 1u | 3u << 8); // P1.00: an output with a strong drive
            return {"nRF52840, on P1.00", 32e6};
        }
    }
    return {};
}

} // namespace

std::unique_ptr<SwoPort> swoPort(DapLink &link)
{
    if (auto *jlink = dynamic_cast<JLink *>(&link))
        return jlink->swo();
    const uint8_t query[] = {0x00, 0xF0}; // its capabilities
    try {
        if (const Bytes r = link.command(query); r.size() >= 3 && r[1] >= 1 && (r[2] & 4))
            return std::make_unique<DapSwo>(link);
    } catch (const std::exception &) { } // it does not know that
    return nullptr;
}

void SwoDecoder::lost()
{
    m_rest.clear();
    m_zeros = 0;
    m_searching = true;
    m_waiting.push_back({.kind = SwoItem::Kind::Lost});
}

void SwoDecoder::feed(std::span<const uint8_t> bytes, std::vector<SwoItem> &out)
{
    using Kind = SwoItem::Kind;
    m_rest.insert(m_rest.end(), bytes.begin(), bytes.end());
    size_t i = 0;
    while (i < m_rest.size()) {
        const uint8_t head = m_rest[i];
        // At least five zeros and 0x80 mark the start of a packet.
        if (head == 0) {
            m_zeros++;
            i++;
            continue;
        }
        const bool synchronised = head == 0x80 && m_zeros >= 5;
        if (std::exchange(m_zeros, 0) && !synchronised && !m_searching) { // no packet begins like that
            m_skipped++;
            m_searching = true;
            m_waiting.push_back({.kind = Kind::Lost});
            i++;
            continue;
        }
        if (synchronised) {
            m_searching = false;
            i++;
            continue;
        }
        if (m_searching) {
            m_skipped++;
            i++;
            continue;
        }
        if (head & 3) { // from the firmware, or the hardware
            const size_t size = (head & 3) == 3 ? 4 : head & 3;
            if (m_rest.size() - i <= size)
                break;
            uint32_t value = 0;
            for (size_t k = 0; k < size; k++)
                value |= uint32_t(m_rest[i + 1 + k]) << (8 * k);
            i += 1 + size;
            const uint32_t id = head >> 3;
            if (!(head & 4))
                m_waiting.push_back({.kind = Kind::Text, .size = uint8_t(size), .id = id, .value = value});
            else if (id == 1 && size == 2 && (value >> 12 & 3))
                m_waiting.push_back({.kind = (value >> 12 & 3) == 1 ? Kind::Enter : (value >> 12 & 3) == 2 ? Kind::Exit : Kind::Return, .id = value & 0x1FF});
            else if (id >= 16 && id < 24 && (id & 1)) // data trace: the value of a write
                m_waiting.push_back({.kind = Kind::Write, .size = uint8_t(size), .id = (id - 16) / 2, .value = value});
            else if (id == 2)
                m_waiting.push_back({.kind = size == 4 ? Kind::Pc : Kind::Asleep, .value = size == 4 ? value : 0});
            continue;
        }
        if (head == 0x70) {
            m_waiting.push_back({.kind = Kind::Overflow});
            i++;
            continue;
        }
        // The others have bytes behind them as long as the highest bit is set.
        size_t end = i;
        while (end < m_rest.size() && (m_rest[end] & 0x80) && end - i < 7)
            end++;
        if (end == m_rest.size())
            break;
        if ((head & 0x0F) == 0) { // a time stamp: cycles since the last one, in the head if it is short
            uint64_t passed = head & 0x80 ? 0 : head >> 4;
            for (size_t k = i + 1; k <= end; k++)
                passed |= uint64_t(m_rest[k] & 0x7F) << (7 * (k - i - 1));
            m_cycles += passed + 1; // the one in which it starts over is not counted
            for (auto &w : m_waiting)
                w.cycles = m_cycles;
            out.insert(out.end(), m_waiting.begin(), m_waiting.end());
            m_waiting.clear();
        } else if ((head & 0x0B) != 0x08 && head != 0x94 && head != 0xB4) { // neither an extension nor a global time stamp
            m_skipped++;
            m_searching = true;
            m_waiting.push_back({.kind = Kind::Lost});
            i++;
            continue;
        }
        i = end + 1;
    }
    m_rest.erase(m_rest.begin(), m_rest.begin() + std::ptrdiff_t(i));
    constexpr size_t kMost = 10000; // without any time stamps, they must not pile up
    if (m_waiting.size() > kMost) {
        for (auto &w : m_waiting)
            w.cycles = m_cycles;
        out.insert(out.end(), m_waiting.begin(), m_waiting.end());
        m_waiting.clear();
    }
}

std::vector<std::pair<uint32_t, uint32_t>> parseWrites(const std::string &text)
{
    std::vector<std::pair<uint32_t, uint32_t>> all;
    std::istringstream lines(text);
    std::string line;
    for (int number = 1; std::getline(lines, line); number++) {
        line = line.substr(0, line.find('#'));
        if (line.find_first_not_of(" \t\r") == std::string::npos)
            continue;
        try {
            size_t used = 0, rest = 0;
            const auto equals = line.find('=');
            const std::string left = line.substr(0, equals), right = equals == std::string::npos ? "" : line.substr(equals + 1);
            const unsigned long long address = std::stoull(left, &used, 0), value = std::stoull(right, &rest, 0);
            if (left.find_first_not_of(" \t", used) != std::string::npos || right.find_first_not_of(" \t\r", rest) != std::string::npos ||
                address > 0xFFFFFFFF || value > 0xFFFFFFFF || (address & 3) || line.find('-') != std::string::npos)
                throw std::invalid_argument("");
            all.emplace_back(uint32_t(address), uint32_t(value));
        } catch (const std::logic_error &) {
            throw std::runtime_error("Line " + std::to_string(number) + " should be like 0x40000268 = 0x0, with an address that is a multiple of 4");
        }
    }
    return all;
}

std::pair<uint32_t, uint32_t> SwoSetup::interval(double coreHz, uint32_t baud, bool interrupts)
{
    // A sample takes 5 bytes and its time up to 3, each with a start and a stop bit. Leave room for the rest.
    const double most = baud * (interrupts ? 0.2 : 0.4) / 80;
    for (const uint32_t tap : {64u, 1024u})
        for (uint32_t n = 1; n <= 16; n++)
            if (coreHz / (tap * n) <= most)
                return {tap * n, (tap == 1024 ? 1u << 9 : 0) | (n - 1) << 1};
    return {16384, 1u << 9 | 15u << 1};
}

std::string SwoSetup::apply(Memory &m, const SwoConfig &config, uint32_t baud, double coreHz)
{
    const uint32_t architecture = m.read32(CPUID) >> 16 & 0xF, part = m.read32(CPUID) >> 4 & 0xFFF;
    if (architecture == 0xC || part == 0xD20)
        throw std::runtime_error("this kind of core has no SWO");
    if (coreHz <= 0 && !config.traceHz)
        throw std::runtime_error("the clock of the core is not known, so the speed cannot be set. Give the trace clock in the SWO settings");
    m.write32(DEMCR, m.read32(DEMCR) | 1u << 24); // TRCENA
    Chip chip;
    if (config.writes.empty())
        chip = prepare(m, coreHz);
    for (const auto &[address, value] : config.writes)
        m.write32(address, value);
    const double hz = config.traceHz ? config.traceHz : chip.traceHz > 0 ? chip.traceHz : coreHz;
    const uint32_t divider = std::max<uint32_t>(1, uint32_t(std::lround(hz / baud)));
    const double actual = hz / divider;
    char text[240];
    if (std::abs(actual / baud - 1) > 0.03) {
        std::snprintf(text, sizeof text, "a trace clock of %.3f MHz cannot make %.3f Mbaud, the nearest is %.3f. Choose another speed", hz / 1e6, baud / 1e6, actual / 1e6);
        throw std::runtime_error(text);
    }

    m.write32(ITM_LAR, 0xC5ACCE55); // ARMv7-M has a lock
    m.write32(ITM_TCR, 0);
    m.write32(DWT_CTRL, (m.read32(DWT_CTRL) & ~kDwtBits) | 1);
    m.write32(TPIU_CSPSR, 1);
    m.write32(TPIU_SPPR, 2); // as a UART
    m.write32(TPIU_ACPR, divider - 1);
    m.write32(TPIU_FFCR, 0x100); // without the formatter
    m.write32(ITM_TPR, 0xF);     // for code without privileges too
    m.write32(ITM_TER, config.text ? 0xFFFFFFFF : 0);
    m.write32(ITM_TCR, 1u << 16 | 0xF); // on, with time stamps, synchronisation and the DWT's packets

    const uint32_t dwt = m.read32(DWT_CTRL);
    const auto [cycles, bits] = interval(coreHz, baud, config.interrupts || !config.traced.empty());
    uint32_t wanted = dwt | 1u << 10; // synchronise every 16M cycles
    const bool able = !(dwt >> 27 & 1) && !(dwt >> 25 & 1);
    m_samples = 0;
    m_turn = 0;
    if (config.profile && able && coreHz > 0) {
        wanted |= kSamples | bits;
        m_first = std::min(bits >> 1 & 15, 15 - (kIntervals - 1));
        m_samples = 0;
        for (uint32_t i = 0; i < kIntervals; i++)
            m_samples += coreHz / (cycles / ((bits >> 1 & 15) + 1) * (m_first + i + 1)) / kIntervals;
    }
    if (config.interrupts && able)
        wanted |= kInterrupts;
    m.write32(DWT_CTRL, wanted);
    m_control = wanted & ~(15u << 1);
    std::snprintf(text, sizeof text, "SWO at %.3f Mbaud from a trace clock of %.3f MHz (%s)%s", actual / 1e6, hz / 1e6,
                  !config.writes.empty() ? "set up by your register writes" : chip.name.empty() ? "chip not known, so its pin and clock are left as they are" : chip.name.c_str(),
                  m_samples > 0 ? (", " + std::to_string(std::lround(m_samples)) + " samples of the program counter per second").c_str() : "");
    return text;
}

void SwoSetup::vary(Memory &m)
{
    if (m_samples > 0)
        m.write32(DWT_CTRL, m_control | (m_first + ++m_turn % kIntervals) << 1);
}

void SwoSetup::undo(Memory &m)
{
    m.write32(DWT_CTRL, (m.read32(DWT_CTRL) & ~kDwtBits));
    m.write32(ITM_TCR, 0);
}

} // namespace probe
