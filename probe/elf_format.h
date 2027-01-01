// The parts of the ELF format that are used here, by the names that the specification gives them.
// Linux has them in <elf.h>, but Windows does not.
#pragma once
#include <cstdint>

namespace probe {

struct Elf32_Ehdr {
    unsigned char e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version, e_entry, e_phoff, e_shoff, e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
};
struct Elf32_Phdr {
    uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
};
struct Elf32_Shdr {
    uint32_t sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, sh_info, sh_addralign, sh_entsize;
};
struct Elf32_Sym {
    uint32_t st_name, st_value, st_size;
    unsigned char st_info, st_other;
    uint16_t st_shndx;
};
struct Elf32_Nhdr {
    uint32_t n_namesz, n_descsz, n_type;
};
static_assert(sizeof(Elf32_Ehdr) == 52 && sizeof(Elf32_Phdr) == 32 && sizeof(Elf32_Shdr) == 40 && sizeof(Elf32_Sym) == 16 && sizeof(Elf32_Nhdr) == 12);

inline constexpr char ELFMAG[] = "\177ELF";
inline constexpr unsigned SELFMAG = 4;
inline constexpr unsigned EI_CLASS = 4, EI_DATA = 5, EI_VERSION = 6; // in e_ident
inline constexpr unsigned char ELFCLASS32 = 1, ELFDATA2LSB = 1, EV_CURRENT = 1;
inline constexpr uint16_t ET_CORE = 4, EM_ARM = 40, EM_RISCV = 243, PN_XNUM = 0xFFFF;
inline constexpr uint32_t EF_ARM_EABI_VER5 = 0x05000000;
inline constexpr uint32_t PT_LOAD = 1, PT_NOTE = 4;
inline constexpr uint32_t PF_X = 1, PF_W = 2, PF_R = 4;
inline constexpr uint32_t SHT_SYMTAB = 2, SHT_PROGBITS = 1, SHT_NOTE = 7, SHT_NOBITS = 8, SHF_WRITE = 1, SHF_ALLOC = 2, SHF_EXECINSTR = 4;
inline constexpr uint16_t SHN_UNDEF = 0;
inline constexpr unsigned STT_NOTYPE = 0, STT_OBJECT = 1, STT_FUNC = 2;
inline constexpr uint32_t NT_PRSTATUS = 1, NT_ARM_VFP = 0x400;
constexpr unsigned ELF32_ST_TYPE(unsigned char info) { return info & 0xF; }

} // namespace probe
