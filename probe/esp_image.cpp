#include "probe/esp_image.h"
#include "probe/log.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace probe {
namespace {

constexpr uint32_t kFlashSize = 0x01000000;
constexpr uint32_t kBuildHash = 144, kHashSize = 32; // in what the program says about itself, at the start of its constants. It is only added to the file

std::optional<Bytes> contentOf(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    return Bytes((std::istreambuf_iterator<char>(file)), {});
}

uint32_t word(const Bytes &b, size_t at)
{
    uint32_t v = 0;
    std::memcpy(&v, &b.at(at + 3) - 3, 4);
    return v;
}

// The pairs of strings in an object of that name.
std::vector<std::pair<std::string, std::string>> stringsIn(const std::string &json, const std::string &name)
{
    std::vector<std::string> found;
    const size_t at = json.find('"' + name + '"'), from = json.find('{', at), to = json.find('}', from);
    if (at != std::string::npos && from != std::string::npos && to != std::string::npos)
        for (size_t i = from; (i = json.find('"', i + 1)) < to;) {
            std::string s;
            while (++i < to && json[i] != '"')
                s += json[i] == '\\' ? json[++i] : json[i];
            found.push_back(s);
        }
    std::vector<std::pair<std::string, std::string>> pairs;
    for (size_t i = 0; i + 1 < found.size(); i += 2)
        pairs.emplace_back(found[i], found[i + 1]);
    return pairs;
}

constexpr uint8_t kMagic = 0xE9;
constexpr uint32_t kHeader = 24;

// The parts of a program in one of these files, at the addresses where it sees them. Nothing if it is no program.
std::vector<Segment> partsOf(const Bytes &file)
{
    std::vector<Segment> parts;
    if (file.size() < kHeader || file[0] != kMagic)
        return parts;
    size_t at = kHeader;
    for (int i = 0; i < file[1]; i++) {
        if (file.size() - at < 8 || word(file, at + 4) > file.size() - at - 8)
            throw std::runtime_error("is damaged");
        const size_t size = word(file, at + 4);
        parts.push_back({word(file, at), Bytes(file.begin() + ptrdiff_t(at + 8), file.begin() + ptrdiff_t(at + 8 + size))});
        at += 8 + size;
    }
    return parts;
}

bool inFlash(const Segment &s) { return s.address >= kEspFlash && s.address - kEspFlash < kFlashSize; }

// Whether all of the ELF is in there.
bool isOf(const std::vector<Segment> &parts, const ProgramImage &elf)
{
    uint32_t about = 0; // where the program describes itself
    for (const Segment &p : parts)
        if (inFlash(p) && p.data.size() >= kBuildHash + kHashSize && word(p.data, 0) == 0xABCD5432)
            about = p.address;
    for (const Segment &s : elf.segments) {
        std::vector<bool> same(s.data.size());
        for (size_t i = 0; i < same.size(); i++)
            same[i] = s.data[i] == 0; // what only fills up the space between two sections is left out
        for (const Segment &p : parts) {
            const uint64_t from = std::max(s.address, p.address), to = std::min(uint64_t(s.address) + s.data.size(), uint64_t(p.address) + p.data.size());
            for (uint64_t a = from; a < to; a++)
                same[a - s.address] = s.data[a - s.address] == p.data[a - p.address] || (about && a - about - kBuildHash < kHashSize);
        }
        if (std::find(same.begin(), same.end(), false) != same.end())
            return false;
    }
    return true;
}

} // namespace

bool needsEspImage(const ProgramImage &elf)
{
    return elf.riscv == true && std::any_of(elf.segments.begin(), elf.segments.end(), inFlash);
}

ProgramImage imageToProgram(const std::string &path)
{
    ProgramImage elf = readImage(path);
    if (!needsEspImage(elf))
        return elf;
    const size_t slash = path.find_last_of("/\\");
    const std::string folder = slash == std::string::npos ? std::string() : path.substr(0, slash + 1);
    const auto list = contentOf(folder + "flasher_args.json");
    if (!list)
        throw std::runtime_error("this program is for the flash of an Espressif chip, which takes more than the ELF. Open the one in the build folder of ESP-IDF, where flasher_args.json is too");
    const std::string json(list->begin(), list->end());
    for (const auto &[name, value] : stringsIn(json, "extra_esptool_args"))
        if (name == "chip" && value != "esp32c6")
            throw std::runtime_error("this program is for an " + value + ", and only the flash of the esp32c6 can be programmed so far");
    ProgramImage image;
    image.entry = elf.entry;
    image.main = elf.main;
    image.riscv = true;
    image.chip = "ESP32-C6";
    bool found = false;
    for (const auto &[offset, name] : stringsIn(json, "flash_files")) {
        char *end = nullptr;
        const unsigned long at = std::strtoul(offset.c_str(), &end, 0);
        if (offset.empty() || *end || at >= kFlashSize)
            throw std::runtime_error("flasher_args.json has a strange place for " + name + ": " + offset);
        const bool whole = name.starts_with('/') || (name.size() > 1 && name[1] == ':');
        auto file = contentOf(whole ? name : folder + name);
        if (!file || file->empty())
            throw std::runtime_error("cannot read " + name + ", which flasher_args.json names. Build the program again");
        if (file->size() > kFlashSize - at)
            throw std::runtime_error(name + " is too large");
        try {
            found = found || isOf(partsOf(*file), elf);
        } catch (const std::exception &e) {
            throw std::runtime_error(name + " " + e.what() + ". Build the program again");
        }
        log("Programming: " + name + " goes to " + offset + " in the flash, with " + std::to_string(file->size()) + " bytes");
        image.segments.push_back({kEspFlash + uint32_t(at), std::move(*file)});
    }
    if (!found)
        throw std::runtime_error("none of the files that flasher_args.json names was made from this ELF. Build the program again, all of it");
    std::sort(image.segments.begin(), image.segments.end(), [](const auto &a, const auto &b) { return a.address < b.address; });
    for (size_t i = 1; i < image.segments.size(); i++)
        if (image.segments[i - 1].address + image.segments[i - 1].data.size() > image.segments[i].address)
            throw std::runtime_error("the files that flasher_args.json names overlap");
    return image;
}

} // namespace probe
