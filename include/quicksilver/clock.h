#pragma once

#include <cstdint>

namespace quicksilver {

// Milliseconds since boot, including time spent suspended. Never goes backwards
// and is unaffected by changes to the system date.
//
// Values are meaningless after a reboot and must never be written to disk.
std::int64_t monotonic_ms();

// Milliseconds since 1970 according to the system date, which may be changed at any
// time, in either direction. For timestamps that must survive a reboot.
std::int64_t unix_ms();

}  // namespace quicksilver
