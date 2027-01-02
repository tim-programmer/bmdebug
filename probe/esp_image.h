// Programs of ESP-IDF. What goes into the flash of an Espressif chip is not what the ELF describes, but files that are made from it: the bootloader, a
// table of partitions and the program. The chip maps parts of these to the addresses in the ELF as the program starts.
#pragma once
#include "probe/flash.h"

namespace probe {

constexpr uint32_t kEspFlash = 0x42000000; // where programs see it, and our routines put its start

// Whether an ELF is for the flash of such a chip.
bool needsEspImage(const ProgramImage &elf);
// What to program for an ELF: what is in it, or for those, the files that the build put next to it. Throws, also if they are not of the same build.
ProgramImage imageToProgram(const std::string &elf);

} // namespace probe
