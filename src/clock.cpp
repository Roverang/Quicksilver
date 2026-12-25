#include "quicksilver/clock.h"

#include <ctime>

namespace quicksilver {

std::int64_t monotonic_ms() {
    // Not std::chrono::steady_clock: on Linux that is CLOCK_MONOTONIC, which
    // stops while the machine is suspended and would prolong every key's life.
    timespec now{};
    ::clock_gettime(CLOCK_BOOTTIME, &now);  // Cannot fail with a valid clock.
    return static_cast<std::int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

}  // namespace quicksilver
