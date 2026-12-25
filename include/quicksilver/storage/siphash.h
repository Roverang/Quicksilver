#pragma once

#include <cstdint>
#include <string_view>

namespace quicksilver {

struct HashSeed {
    std::uint64_t k0 = 0;
    std::uint64_t k1 = 0;

    // Unpredictable seed from the operating system.
    static HashSeed random();
};

// SipHash-2-4, a keyed hash by Aumasson and Bernstein. Without the seed, a
// client cannot construct keys that all land in one bucket.
std::uint64_t siphash24(std::string_view data, const HashSeed& seed);

}  // namespace quicksilver
