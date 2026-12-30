#include "probe/rtos.h"
#include "probe/elf_symbols.h"

namespace probe {

std::unique_ptr<Rtos> findRtos(const Program &program) 
{
    if (auto rtos = findFreeRtos(program))
        return rtos;
    return findThreadX(program);
}

std::string rtosInSymbols(const std::string &elfPath)
{
    const auto symbols = readVariables(elfPath);
    if (symbols.contains("_tx_thread_created_ptr") && symbols.contains("_tx_thread_current_ptr"))
        return "ThreadX";
    return symbols.contains("pxReadyTasksLists") && (symbols.contains("pxCurrentTCB") || symbols.contains("pxCurrentTCBs")) ? "FreeRTOS" : "";
}

} // namespace probe
