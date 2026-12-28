#include "probe/pause.h"

#include <thread>

#ifdef _WIN32
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 2
#endif

void probe::pauseFor(std::chrono::microseconds time)
{
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER due;
    due.QuadPart = -10 * time.count(); // from now, in units of 100 ns
    if (time.count() > 0 && timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(timer, INFINITE);
    else
        std::this_thread::sleep_for(time);
    if (timer)
        CloseHandle(timer);
}
#else
void probe::pauseFor(std::chrono::microseconds time) { std::this_thread::sleep_for(time); }
#endif
