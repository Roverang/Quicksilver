#pragma once

#include <cstdint>

namespace quicksilver {

// Milliseconds since boot, including time spent suspended. Never goes backwards
// and is unaffected by changes to the system date.
//
// Values are meaningless after a reboot and must never be written to disk.
std::int64_t monotonic_ms();

}  // namespace quicksilver
