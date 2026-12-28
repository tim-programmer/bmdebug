#include "probe/elf_file.h"

#include <cstring>
#include <stdexcept>

namespace probe {

ElfFile::ElfFile(const std::string &path) : m_path(path), m_file(path, std::ios::binary | std::ios::ate)
{
    if (!m_file)
        throw std::runtime_error("cannot open " + path);
    m_size = uint64_t(m_file.tellg());
    if (m_size < sizeof m_header)
        throw std::runtime_error(path + " is not an ELF file");
    read(0, &m_header, sizeof m_header);
    if (std::memcmp(m_header.e_ident, ELFMAG, SELFMAG) != 0 || m_header.e_ident[EI_CLASS] != ELFCLASS32 || m_header.e_ident[EI_DATA] != ELFDATA2LSB)
        throw std::runtime_error(path + " is not a 32-bit little-endian ELF");
}

void ElfFile::damaged() const { throw std::runtime_error(m_path + ": truncated or corrupt ELF"); }

void ElfFile::read(uint64_t offset, void *to, uint64_t size)
{
    if (offset > m_size || size > m_size - offset)
        damaged();
    m_file.seekg(std::streamoff(offset));
    if (!m_file.read(static_cast<char *>(to), std::streamsize(size)))
        throw std::runtime_error("error reading " + m_path);
}

std::vector<Elf32_Phdr> ElfFile::loads()
{
    if (m_header.e_phnum && m_header.e_phentsize != sizeof(Elf32_Phdr))
        damaged();
    auto all = list<Elf32_Phdr>(m_header.e_phoff, m_header.e_phnum);
    std::erase_if(all, [](const auto &p) { return p.p_type != PT_LOAD; });
    return all;
}

std::vector<Elf32_Shdr> ElfFile::sections()
{
    if (m_header.e_shnum && m_header.e_shentsize != sizeof(Elf32_Shdr))
        damaged();
    return list<Elf32_Shdr>(m_header.e_shoff, m_header.e_shnum);
}

} // namespace probe
