#include "probe/rtos.h"
#include "probe/elf_symbols.h"

namespace probe {

std::unique_ptr<Rtos> findRtos(const Program &program) { return findFreeRtos(program); }

std::string rtosInSymbols(const std::string &elfPath)
{
    const auto symbols = readVariables(elfPath);
    return symbols.contains("pxReadyTasksLists") && (symbols.contains("pxCurrentTCB") || symbols.contains("pxCurrentTCBs")) ? "FreeRTOS" : "";
}

} // namespace probe
