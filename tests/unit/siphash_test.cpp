#include "quicksilver/storage/siphash.h"

#include <gtest/gtest.h>

#include <string>

namespace quicksilver {
namespace {

// Published SipHash-2-4 vectors: key 00 01 .. 0f, input 00 01 .. (n-1).
TEST(SipHash, MatchesReferenceVectors) {
    const HashSeed seed{0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL};
    std::string input;
    for (char c = 0; c < 15; ++c) {
        input.push_back(c);
    }
    const auto hash = [&](std::size_t n) { return siphash24(input.substr(0, n), seed); };
    EXPECT_EQ(hash(0), 0x726fdb47dd0e0e31ULL);
    EXPECT_EQ(hash(1), 0x74f839c593dc67fdULL);
    EXPECT_EQ(hash(8), 0x93f5f5799a932462ULL);
    EXPECT_EQ(hash(15), 0xa129ca6149be45e5ULL);
}

TEST(SipHash, RandomSeedsDiffer) {
    EXPECT_NE(siphash24("key", HashSeed::random()), siphash24("key", HashSeed::random()));
}

}  // namespace
}  // namespace quicksilver
