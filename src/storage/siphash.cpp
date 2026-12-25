// Written from the algorithm description in "SipHash: a fast short-input PRF"
// (Aumasson and Bernstein, 2012).

#include "quicksilver/storage/siphash.h"

#include <cstddef>
#include <random>

namespace quicksilver {

namespace {

std::uint64_t rotate_left(std::uint64_t x, int bits) { return (x << bits) | (x >> (64 - bits)); }

struct State {
    std::uint64_t v0, v1, v2, v3;

    void round() {
        v0 += v1;
        v2 += v3;
        v1 = rotate_left(v1, 13) ^ v0;
        v3 = rotate_left(v3, 16) ^ v2;
        v0 = rotate_left(v0, 32);
        v2 += v1;
        v0 += v3;
        v1 = rotate_left(v1, 17) ^ v2;
        v3 = rotate_left(v3, 21) ^ v0;
        v2 = rotate_left(v2, 32);
    }

    void absorb(std::uint64_t word) {
        v3 ^= word;
        round();
        round();
        v0 ^= word;
    }
};

// Little-endian load of up to eight bytes. Compilers reduce the eight-byte case
// to a single load.
std::uint64_t load(const char* bytes, std::size_t count) {
    std::uint64_t word = 0;
    for (std::size_t i = 0; i < count; ++i) {
        word |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[i])) << (8 * i);
    }
    return word;
}

}  // namespace

HashSeed HashSeed::random() {
    std::random_device device;
    const auto word = [&device] {
        const std::uint64_t high = device();
        return (high << 32) | device();
    };
    HashSeed seed;
    seed.k0 = word();
    seed.k1 = word();
    return seed;
}

std::uint64_t siphash24(std::string_view data, const HashSeed& seed) {
    State s{seed.k0 ^ 0x736f6d6570736575ULL, seed.k1 ^ 0x646f72616e646f6dULL,
            seed.k0 ^ 0x6c7967656e657261ULL, seed.k1 ^ 0x7465646279746573ULL};
    const std::size_t tail = data.size() % 8;
    const std::size_t whole = data.size() - tail;
    for (std::size_t i = 0; i < whole; i += 8) {
        s.absorb(load(data.data() + i, 8));
    }
    // The last word holds the leftover bytes and, in its top byte, the length.
    s.absorb((static_cast<std::uint64_t>(data.size()) << 56) | load(data.data() + whole, tail));
    s.v2 ^= 0xff;
    for (int i = 0; i < 4; ++i) {
        s.round();
    }
    return s.v0 ^ s.v1 ^ s.v2 ^ s.v3;
}

}  // namespace quicksilver
