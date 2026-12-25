#include "quicksilver/byte_buffer.h"

#include <gtest/gtest.h>

#include <deque>
#include <random>

namespace quicksilver {
namespace {

TEST(ByteBuffer, MatchesReferenceQueueUnderRandomOperations) {
    std::mt19937 rng(12345);
    ByteBuffer buffer;
    std::string reference;
    for (int i = 0; i < 20000; ++i) {
        if (rng() % 2 == 0) {
            const std::string bytes(rng() % 50, static_cast<char>(rng() % 256));
            buffer.append(bytes);
            reference += bytes;
        } else {
            const std::size_t n = rng() % (reference.size() + 1);
            buffer.consume(n);
            reference.erase(0, n);
        }
        ASSERT_EQ(buffer.view(), reference);
        ASSERT_EQ(buffer.empty(), reference.empty());
    }
}

}  // namespace
}  // namespace quicksilver
