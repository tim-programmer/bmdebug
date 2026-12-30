#include "probe/values.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace probe {
namespace {

using Kind = TypeInfo::Kind;
using Encoding = TypeInfo::Encoding;
using State = Formatted::State;
constexpr uint32_t kMaxText = 64;   // characters read of a string
constexpr uint32_t kMaxVariant = 64; // bytes of a Rust enum read to show what it holds

uint64_t lowBits(unsigned n) { return n >= 64 ? ~uint64_t(0) : (uint64_t(1) << n) - 1; }

int64_t extend(uint64_t v, unsigned bits)
{
    const unsigned unused = 64 - bits;
    return int64_t(v << unused) >> unused;
}

struct Place {
    uint32_t bytes = 0; // to read or write
    unsigned shift = 0, bits = 0;
};

Place placeOf(const TypeInfo &t, const Node &n)
{
    if (n.bitSize)
        return {uint32_t(n.bitOffset + n.bitSize + 7) / 8, n.bitOffset, n.bitSize};
    const uint32_t size = t.kind == Kind::Scalar ? typeSize(t.scalar) : 8;
    return {size, 0, 8 * size};
}

bool isNumber(const TypeInfo &t) { return t.kind == Kind::Scalar || t.kind == Kind::Wide; }

// A pointer to characters with their number next to it, as Rust, Zig and others have.
struct Slice {
    uint32_t pointer, length; // offsets
};
std::optional<Slice> sliceOf(const Program &p, const TypeInfo &t)
{
    if (t.kind != Kind::Struct || t.members.size() != 2)
        return std::nullopt;
    for (size_t i = 0; i < 2; i++) {
        const auto &data = t.members[i], &length = t.members[1 - i];
        const TypeInfo &l = p.types[size_t(length.type)];
        if (p.types[size_t(data.type)].text != TypeInfo::Text::No && l.kind == Kind::Scalar && l.size == 4 &&
            l.encoding != Encoding::Float &&
            (length.name == "len" || length.name == "length" || length.name == "count"))
            return Slice{data.offset, length.offset};
    }
    return std::nullopt;
}

bool isCharArray(const Program &p, const TypeInfo &t)
{
    return t.kind == Kind::Array && p.types[size_t(t.element)].encoding == Encoding::Char &&
           p.types[size_t(t.element)].kind == Kind::Scalar;
}

// How much to read at `address`. Only within the program itself: a stray pointer could lead
// to a peripheral, where even reading has effects.
uint32_t readableText(const Program &p, uint32_t address)
{
    for (const auto &s : p.segments)
        if (address >= s.address && address - s.address < s.size)
            return std::min(kMaxText, s.size - (address - s.address));
    return 0;
}

std::string quote(const uint8_t *data, size_t size, bool terminated, bool more)
{
    std::string out = "\"";
    for (size_t i = 0; i < size; i++) {
        const uint8_t c = data[i];
        if (terminated && c == 0) {
            more = false;
            break;
        }
        char hex[8];
        if (c == '"' || c == '\\')
            (out += '\\') += char(c);
        else if (c == '\n')
            out += "\\n";
        else if (c == '\r')
            out += "\\r";
        else if (c == '\t')
            out += "\\t";
        else if (c < 0x20 || c >= 0x7F)
            out.append(hex, size_t(std::snprintf(hex, sizeof hex, "\\x%02x", c)));
        else
            out += char(c);
    }
    return out + (more ? "\"…" : "\"");
}

template <typename T> std::string shortest(T v)
{
    char text[40];
    return std::string(text, std::to_chars(text, text + sizeof text, v).ptr);
}

std::string hexText(uint64_t v, unsigned digits)
{
    char text[24];
    std::snprintf(text, sizeof text, "0x%0*llx", int(digits), static_cast<unsigned long long>(v));
    return text;
}

std::string numberText(const TypeInfo &t, uint64_t raw, unsigned bits, bool hex)
{
    if (t.encoding == Encoding::Float)
        return bits == 64 ? shortest(std::bit_cast<double>(raw)) : shortest(std::bit_cast<float>(uint32_t(raw)));
    const std::string number = hex                               ? hexText(raw, (bits + 3) / 4)
                               : t.encoding == Encoding::Signed ? std::to_string(extend(raw, bits))
                                                                : std::to_string(raw);
    for (const auto &e : t.enumerators)
        if ((uint64_t(e.value) & lowBits(bits)) == raw)
            return e.name + " (" + number + ")";
    switch (t.encoding) {
    case Encoding::Bool:
        return raw > 1 || hex ? number : raw ? "true" : "false";
    case Encoding::Char:
    case Encoding::Unicode:
        if (raw >= 0x20 && raw < 0x7F)
            return number + " '" + char(raw) + "'";
        return t.encoding == Encoding::Unicode ? "U+" + hexText(raw, 4).substr(2) : number;
    case Encoding::Pointer:
        return hexText(raw, 8);
    default:
        return number;
    }
}

uint64_t little(const uint8_t *p, uint32_t size)
{
    uint64_t v = 0;
    std::memcpy(&v, p, size);
    return v;
}

void addRange(uint32_t address, uint32_t size, std::vector<uint32_t> &words)
{
    for (uint32_t a = address & ~3u; size > 0 && a < address + size; a += 4)
        words.push_back(a);
}

uint32_t ownSize(const Program &p, const TypeInfo &t, const Node &n)
{
    if (isNumber(t))
        return placeOf(t, n).bytes;
    if (isCharArray(p, t))
        return std::min(t.count, kMaxText);
    if (!t.variants.empty())
        return t.size <= kMaxVariant ? t.size : 0;
    return sliceOf(p, t) ? t.size : 0;
}

Formatted::State stateOf(Snapshot::Result r)
{
    return r == Snapshot::Result::Ok ? State::Ok : r == Snapshot::Result::Missing ? State::Missing : State::Unreadable;
}

} // namespace

Snapshot::Snapshot(std::vector<uint32_t> words, std::vector<uint32_t> values, std::vector<bool> ok)
    : m_words(std::move(words)), m_values(std::move(values)), m_ok(std::move(ok))
{
}

Snapshot::Result Snapshot::read(uint32_t address, uint32_t size, uint8_t *out) const
{
    if (size == 0)
        return Result::Ok;
    const uint32_t first = address & ~3u, count = (address + size - first + 3) / 4;
    const auto it = std::lower_bound(m_words.begin(), m_words.end(), first);
    const auto at = size_t(it - m_words.begin());
    if (at + count > m_words.size() || m_words[at] != first || m_words[at + count - 1] != first + 4 * (count - 1))
        return Result::Missing;
    for (size_t i = at; i < at + count; i++)
        if (!m_ok[i])
            return Result::Failed;
    std::memcpy(out, reinterpret_cast<const uint8_t *>(&m_values[at]) + (address & 3), size);
    return Result::Ok;
}

// Pointers may lead to a heap that the ELF says nothing about, but not among peripherals.
static bool isMemory(const Program &p, uint32_t address)
{
    return (address >= 0x20000000 && address < 0x40000000) ||
           std::any_of(p.segments.begin(), p.segments.end(), [&](const auto &s) { return address >= s.address && address - s.address < s.size; });
}

// `read` gets the value of a pointer that is in its place itself, or nothing if that is not known yet:
// then things stay as they were.
template <typename Read> static bool placeBy(const Program &program, Node &node, const Read &read)
{
    if (!node.via)
        return true;
    Node pointer = *node.via;
    const std::optional<uint32_t> value = placeBy(program, pointer, read) ? read(pointer) : 0;
    if (pointer.target != node.via->target || pointer.via != node.via->via) // some way along at least
        node.via = std::make_shared<const Node>(std::move(pointer));
    if (!value)
        return node.placed();
    uint32_t target = *value;
    if (!isMemory(program, target))
        target = 0;
    for (auto &g : node.guards)
        g.address += target - node.target;
    node.address += target - node.target;
    node.target = target;
    return target != 0;
}

bool place(const Program &program, Node &node, const Snapshot &snapshot)
{
    return placeBy(program, node, [&](const Node &pointer) -> std::optional<uint32_t> {
        uint8_t bytes[4] = {};
        const auto state = formatValue(program, pointer, snapshot, false).state; // it can be in an inactive variant
        if (state == State::Missing)
            return std::nullopt;
        return state == State::Ok && snapshot.read(pointer.address, 4, bytes) == Snapshot::Result::Ok ? uint32_t(little(bytes, 4)) : 0;
    });
}

bool place(const Program &program, Node &node, Memory &memory)
{
    return placeBy(program, node, [&](const Node &pointer) -> std::optional<uint32_t> { return uint32_t(little(memory.readBytes(pointer.address, 4).data(), 4)); });
}

void addWords(const Program &program, const Node &node, uint32_t text, std::vector<uint32_t> &words)
{
    if (node.via)
        addWords(program, *node.via, 0, words);
    if (!node.placed())
        return;
    for (const auto &g : node.guards) {
        const TypeInfo &t = program.types[size_t(g.type)];
        addRange(g.address + t.tagOffset, t.tagSize, words);
    }
    const TypeInfo &t = program.types[size_t(node.type)];
    addRange(node.address, ownSize(program, t, node), words);
    if (!t.variants.empty())
        addRange(node.address + t.tagOffset, t.tagSize, words);
    if (text)
        addRange(text, readableText(program, text), words);
}

Formatted formatValue(const Program &program, const Node &node, const Snapshot &snapshot, bool hex)
{
    Formatted out;
    if (!node.placed()) {
        out.state = State::Inactive;
        return out;
    }
    uint8_t tagBytes[8] = {};
    const auto activeVariant = [&](uint32_t address, const TypeInfo &t, int &variant) {
        const auto r = snapshot.read(address + t.tagOffset, t.tagSize, tagBytes);
        variant = t.variant(little(tagBytes, t.tagSize));
        return stateOf(r);
    };
    for (const auto &g : node.guards) {
        int active = -1;
        out.state = activeVariant(g.address, program.types[size_t(g.type)], active);
        if (out.state != State::Ok)
            return out;
        if (active != g.variant) {
            out.state = State::Inactive;
            return out;
        }
    }

    const TypeInfo &t = program.types[size_t(node.type)];
    uint8_t bytes[std::max(kMaxText, kMaxVariant)] = {};
    out.state = stateOf(snapshot.read(node.address, ownSize(program, t, node), bytes));
    if (out.state != State::Ok)
        return out;

    // The string is shown once its text has been read too, which takes a second round.
    const auto addText = [&](uint32_t address, bool terminated, uint32_t length) {
        const uint32_t readable = readableText(program, address), size = std::min(readable, length);
        if (!readable)
            return;
        out.textAddress = address;
        uint8_t text[kMaxText];
        if (snapshot.read(address, size, text) == Snapshot::Result::Ok)
            out.text += (out.text.empty() ? "" : " ") + quote(text, size, terminated, terminated || length > size);
    };
    if (isNumber(t)) {
        const Place place = placeOf(t, node);
        const uint64_t raw = little(bytes, place.bytes) >> place.shift & lowBits(place.bits);
        out.text = numberText(t, raw, place.bits, hex);
        if (t.text == TypeInfo::Text::Terminated)
            addText(uint32_t(raw), true, kMaxText);
    } else if (isCharArray(program, t)) {
        const uint32_t size = std::min(t.count, kMaxText);
        out.text = quote(bytes, size, true, t.count > size);
    } else if (!t.variants.empty()) {
        int active = -1;
        out.state = activeVariant(node.address, t, active);
        if (out.state != State::Ok || active < 0)
            return out;
        out.text = t.variants[size_t(active)].name;
        // "Some(7)" says more than "Some".
        for (const auto &m : t.members) {
            const TypeInfo &held = program.types[size_t(m.type)];
            if (m.variant != active || t.size > kMaxVariant)
                continue;
            // Rust wraps it in a struct, and Alloy does not.
            const bool wrapped = held.members.size() == 1 && !held.members[0].bitSize;
            const TypeInfo &number = wrapped ? program.types[size_t(held.members[0].type)] : held;
            const uint32_t offset = m.offset + (wrapped ? held.members[0].offset : 0);
            if (!isNumber(number) || offset + number.size > t.size)
                continue;
            const Place place = placeOf(number, {});
            out.text += "(" + numberText(number, little(bytes + offset, place.bytes), place.bits, hex) + ")";
        }
    } else if (const auto slice = sliceOf(program, t)) {
        addText(uint32_t(little(bytes + slice->pointer, 4)), false, uint32_t(little(bytes + slice->length, 4)));
    }
    return out;
}

bool isEditable(const Program &program, const Node &node)
{
    if (!isNumber(program.types[size_t(node.type)]) || !node.placed())
        return false;
    if (node.via && node.address >= 0x20000000 && node.address < 0x40000000)
        return true;
    return std::any_of(program.segments.begin(), program.segments.end(), [&](const auto &s) {
        return s.writable && node.address >= s.address && node.address - s.address < s.size;
    });
}

std::vector<std::string> choices(const Program &program, const Node &node)
{
    const TypeInfo &t = program.types[size_t(node.type)];
    if (t.encoding == Encoding::Bool && t.enumerators.empty() && isNumber(t))
        return {"false", "true"};
    std::vector<std::string> names;
    for (const auto &e : t.enumerators)
        names.push_back(e.name);
    return names;
}

Edit parseValue(const Program &program, const Node &node, std::string_view text)
{
    const TypeInfo &t = program.types[size_t(node.type)];
    if (!isNumber(t) || !node.placed())
        throw std::invalid_argument("this cannot be edited");
    while (!text.empty() && text.front() == ' ')
        text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ')
        text.remove_suffix(1);
    const std::string shown = "\"" + std::string(text) + "\"";
    const Place place = placeOf(t, node);

    const auto parse = [&]() -> uint64_t {
        if (t.encoding == Encoding::Float) {
            double v = 0;
            const char *begin = text.data() + (text.starts_with('+') ? 1 : 0), *end = text.data() + text.size();
            const auto r = std::from_chars(begin, end, v);
            if (r.ec != std::errc() || r.ptr != end)
                throw std::invalid_argument(shown + " is not a number");
            if (place.bits == 64)
                return std::bit_cast<uint64_t>(v);
            if (std::isfinite(v) && std::abs(v) > double(std::numeric_limits<float>::max()))
                throw std::invalid_argument(shown + " is too large for a float");
            return std::bit_cast<uint32_t>(float(v));
        }
        // As shown: "FAST (2)" or "65 'A'".
        for (const auto &e : t.enumerators)
            if (text == e.name || (text.starts_with(e.name) && text.substr(e.name.size()).starts_with(" (")))
                return uint64_t(e.value) & lowBits(place.bits);
        if (t.encoding == Encoding::Bool && (text == "true" || text == "false"))
            return text == "true";
        const bool character = t.encoding == Encoding::Char || t.encoding == Encoding::Unicode;
        if (character && text.size() == 3 && text.front() == '\'' && text.back() == '\'')
            return uint8_t(text[1]);
        std::string_view digits = text;
        if (character && digits.size() > 4 && digits.back() == '\'')
            digits.remove_suffix(4);
        const bool negative = digits.starts_with('-');
        if (negative || digits.starts_with('+'))
            digits.remove_prefix(1);
        int base = 10;
        if (digits.starts_with("0x") || digits.starts_with("0X"))
            base = 16;
        else if (digits.starts_with("0b") || digits.starts_with("0B"))
            base = 2;
        if (base != 10)
            digits.remove_prefix(2);
        uint64_t v = 0;
        const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), v, base);
        if (r.ec == std::errc::invalid_argument || r.ptr != digits.data() + digits.size())
            throw std::invalid_argument(shown + (t.enumerators.empty() ? " is not a whole number"
                                                                       : " is neither a name nor a number"));
        // In hex or binary, a signed variable takes its bit pattern as well.
        const bool isSigned = t.encoding == Encoding::Signed || (t.encoding == Encoding::Char && negative);
        const uint64_t most = isSigned && (base == 10 || negative) ? lowBits(place.bits - 1) + (negative ? 1 : 0)
                              : negative                            ? 0 : lowBits(place.bits);
        if (r.ec != std::errc() || v > most)
            throw std::invalid_argument(shown + " does not fit in " + std::to_string(place.bits) +
                                        (place.bits == 1 ? " bit" : isSigned ? " bits, signed" : " bits, unsigned"));
        return (negative ? 0 - v : v) & lowBits(place.bits);
    };
    const uint64_t value = parse() << place.shift, mask = lowBits(place.bits) << place.shift;
    Edit edit{node.address, Bytes(place.bytes), Bytes(place.bytes)};
    std::memcpy(edit.data.data(), &value, place.bytes);
    std::memcpy(edit.mask.data(), &mask, place.bytes);
    return edit;
}

void write(Memory &memory, const Edit &edit)
{
    Bytes data = edit.data;
    if (std::any_of(edit.mask.begin(), edit.mask.end(), [](uint8_t m) { return m != 0xFF; })) {
        const Bytes now = memory.readBytes(edit.address, uint32_t(data.size()));
        for (size_t i = 0; i < data.size(); i++)
            data[i] = uint8_t((now[i] & ~edit.mask[i]) | (data[i] & edit.mask[i]));
    }
    memory.writeBytes(edit.address, data);
}

} // namespace probe
