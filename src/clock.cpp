#include "quicksilver/clock.h"

#include <ctime>

namespace quicksilver {

namespace {

std::int64_t read_clock(clockid_t clock) {
    timespec now{};
    ::clock_gettime(clock, &now);  // Cannot fail with a valid clock.
    return static_cast<std::int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

}  // namespace

std::int64_t monotonic_ms() {
    // Not std::chrono::steady_clock: on Linux that is CLOCK_MONOTONIC, which
    // stops while the machine is suspended and would prolong every key's life.
    return read_clock(CLOCK_BOOTTIME);
}

std::int64_t unix_ms() { return read_clock(CLOCK_REALTIME); }

}  // namespace quicksilver
