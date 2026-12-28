#include "quicksilver/persistence/crc32c.h"

#include <array>

#if defined(__x86_64__)
#include <nmmintrin.h>

#include <cstring>
#endif

namespace quicksilver {

namespace {

constexpr std::array<std::uint32_t, 256> make_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0x82f63b78U : 0U);
        }
        table[i] = crc;
    }
    return table;
}

constexpr std::array<std::uint32_t, 256> kTable = make_table();

#if defined(__x86_64__)
// SSE 4.2 has an instruction for exactly this polynomial.
__attribute__((target("sse4.2"))) std::uint32_t crc32c_sse42(std::string_view data) {
    std::uint64_t crc = ~0U;
    const char* p = data.data();
    std::size_t left = data.size();
    for (; left >= 8; left -= 8, p += 8) {
        std::uint64_t word;
        std::memcpy(&word, p, sizeof word);
        crc = _mm_crc32_u64(crc, word);
    }
    auto crc32 = static_cast<std::uint32_t>(crc);
    for (; left > 0; --left, ++p) {
        crc32 = _mm_crc32_u8(crc32, static_cast<unsigned char>(*p));
    }
    return ~crc32;
}
#endif

}  // namespace

std::uint32_t crc32c(std::string_view data) {
#if defined(__x86_64__)
    static const bool has_sse42 = __builtin_cpu_supports("sse4.2") != 0;
    if (has_sse42) {
        return crc32c_sse42(data);
    }
#endif
    return crc32c_portable(data);
}

std::uint32_t crc32c_portable(std::string_view data) {
    std::uint32_t crc = ~0U;
    for (const char c : data) {
        crc = (crc >> 8) ^ kTable[(crc ^ static_cast<unsigned char>(c)) & 0xff];
    }
    return ~crc;
}

}  // namespace quicksilver
