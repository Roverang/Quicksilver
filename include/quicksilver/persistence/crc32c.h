#pragma once

#include <cstdint>
#include <string_view>

namespace quicksilver {

// CRC-32C (Castagnoli). Detects accidental damage; it is not a defense against
// deliberate modification.
std::uint32_t crc32c(std::string_view data);

}  // namespace quicksilver
