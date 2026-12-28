// How much memory this program takes, in MB.
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#else
#include <fstream>
#include <unistd.h>
#endif

inline double residentMb()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS use{};
    GetProcessMemoryInfo(GetCurrentProcess(), &use, sizeof use);
    return double(use.WorkingSetSize) / 1e6;
#else
    long total = 0, resident = 0;
    std::ifstream("/proc/self/statm") >> total >> resident;
    return double(resident) * double(sysconf(_SC_PAGESIZE)) / 1e6;
#endif
}
