// Waits for a short time. On Windows, std::this_thread::sleep_for() takes at least 16 ms.
#pragma once
#include <chrono>

namespace probe {

void pauseFor(std::chrono::microseconds time);

} // namespace probe
