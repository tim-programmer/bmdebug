#include "probe/source_lines.h"

#include <cstdlib>
#include <dwarf.h>
#include <elfutils/libdw.h>
#include <fcntl.h>
#include <unistd.h>

namespace probe {

struct SourceLines::Impl {
    int fd = -1;
    Dwarf *dwarf = nullptr;
    ~Impl()
    {
        if (dwarf)
            dwarf_end(dwarf);
        if (fd >= 0)
            close(fd);
    }
};

SourceLines::SourceLines(const std::string &elf) : d(std::make_unique<Impl>())
{
    d->fd = open(elf.c_str(), O_RDONLY | O_CLOEXEC);
    if (d->fd >= 0)
        d->dwarf = dwarf_begin(d->fd, DWARF_C_READ);
}

SourceLines::~SourceLines() = default;

SourceLines::Place SourceLines::find(uint32_t address) const
{
    Place place;
    Dwarf_CU *cu = nullptr;
    Dwarf_Die die;
    uint8_t type;
    while (d->dwarf && dwarf_get_units(d->dwarf, cu, &cu, nullptr, &type, &die, nullptr) == 0) {
        if (type != DW_UT_compile || dwarf_haspc(&die, address) <= 0)
            continue;
        if (Dwarf_Line *line = dwarf_getsrc_die(&die, address)) {
            if (const char *file = dwarf_linesrc(line, nullptr, nullptr))
                place.file = file;
            dwarf_lineno(line, &place.line);
        }
        Dwarf_Die *scopes = nullptr; // innermost first, so inlined functions win
        const int n = dwarf_getscopes(&die, address, &scopes);
        for (int i = 0; i < n && place.function.empty(); i++) {
            const int tag = dwarf_tag(&scopes[i]);
            if (tag == DW_TAG_subprogram || tag == DW_TAG_inlined_subroutine)
                if (const char *name = dwarf_diename(&scopes[i]))
                    place.function = name;
        }
        std::free(scopes);
        break;
    }
    return place;
}

} // namespace probe
