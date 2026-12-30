#include "probe/rtos.h"
#include "probe/elf_symbols.h"

namespace probe {

std::unique_ptr<Rtos> findRtos(const Program &program)
{
    if (auto rtos = findFreeRtos(program))
        return rtos;
    if (auto rtos = findThreadX(program))
        return rtos;
    if (auto rtos = findRtx(program))
        return rtos;
    return findZephyr(program);
}

std::string rtosInSymbols(const std::string &elfPath)
{
    const auto symbols = readVariables(elfPath);
    if (symbols.contains("_tx_thread_created_ptr") && symbols.contains("_tx_thread_current_ptr"))
        return "ThreadX";
    if (symbols.contains("osRtxInfo"))
        return "RTX5";
    if (symbols.contains("_kernel") && symbols.contains("z_idle_threads"))
        return "Zephyr";
    return symbols.contains("pxReadyTasksLists") && (symbols.contains("pxCurrentTCB") || symbols.contains("pxCurrentTCBs")) ? "FreeRTOS" : "";
}

} // namespace probe
