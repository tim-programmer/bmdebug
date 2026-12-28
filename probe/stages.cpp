#include "probe/stages.h"
#include "probe/elf_file.h"

#include <algorithm>

namespace probe {
namespace {

bool contains(const Program::Segment &s, uint32_t address) { return address >= s.address && address - s.address < s.size; }

} // namespace

std::vector<size_t> programsAt(std::span<const Program *const> programs, uint32_t address)
{
    for (const bool writable : {false, true}) {
        std::vector<size_t> found;
        for (size_t i = 0; i < programs.size(); i++) {
            const auto &all = programs[i]->segments;
            if (std::any_of(all.begin(), all.end(), [&](const auto &s) { return s.writable == writable && contains(s, address); }))
                found.push_back(i);
        }
        if (!found.empty())
            return found;
    }
    return {};
}

bool overlap(const Program &a, const Program &b)
{
    for (const auto &x : a.segments)
        for (const auto &y : b.segments)
            if (!x.writable && !y.writable && (contains(x, y.address) || contains(y, x.address)))
                return true;
    return false;
}

std::vector<Piece> piecesOf(const std::string &elf, uint32_t address)
{
    constexpr uint32_t kPiece = 256, kSpread = 8;
    std::vector<Piece> pieces;
    try {
        ElfFile file(elf);
        for (const auto &ph : file.loads()) {
            if ((ph.p_flags & PF_W) || ph.p_filesz < 4)
                continue;
            const uint32_t start = ph.p_vaddr, size = ph.p_filesz & ~3u;
            const auto add = [&](uint32_t at, uint32_t wanted) { // from the start of the segment
                at &= ~3u;
                if (const uint32_t n = std::min(wanted, size - at))
                    pieces.push_back({start + at, file.list<uint8_t>(uint64_t(ph.p_offset) + at, n)});
            };
            add(0, kPiece);
            if (address >= start && address - start < size)
                add(address - start < kPiece / 2 ? 0 : address - start - kPiece / 2, kPiece);
            for (uint32_t k = 1; k < kSpread; k++)
                add(uint32_t(uint64_t(size) * k / kSpread), kPiece / 4);
        }
    } catch (const std::exception &) { // what there is has to do
    }
    return pieces;
}

bool holds(Memory &memory, const std::vector<Piece> &pieces)
{
    try {
        return !pieces.empty() && std::all_of(pieces.begin(), pieces.end(), [&](const Piece &p) {
            return memory.readBytes(p.address, uint32_t(p.data.size())) == p.data;
        });
    } catch (const std::exception &) { // such as erased flash
        memory.clearErrors(); // throws if it is the connection
        return false;
    }
}

} // namespace probe
