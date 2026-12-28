#pragma once

#include <cstdint>
#include <string_view>

namespace quicksilver {

// CRC-32C (Castagnoli). Detects accidental damage; it is not a defense against
// deliberate modification.
// Uses the processor's instruction for it if there is one.
std::uint32_t crc32c(std::string_view data);

// The same without special instructions, one byte at a time. Exposed for tests.
std::uint32_t crc32c_portable(std::string_view data);

}  // namespace quicksilver
