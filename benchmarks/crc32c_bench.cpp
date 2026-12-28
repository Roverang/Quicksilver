// Time to compute the log's checksum over one value, compared with copying it.
// Prints one JSON object per size.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>

#include "quicksilver/persistence/crc32c.h"

namespace {

template <typename Work>
double microseconds_per_call(int calls, Work work) {
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < calls; ++i) {
        work(i);
    }
    return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - start)
               .count() /
           calls;
}

}  // namespace

int main() {
    volatile std::uint32_t sink = 0;  // Keeps the work from being optimized away.
    for (const std::size_t size : {std::size_t{100}, std::size_t{1024}, std::size_t{16384}}) {
        std::string value(size, 'x');
        std::string copy;
        const int calls = static_cast<int>(100000000 / size);
        const double checksum = microseconds_per_call(calls, [&](int i) {
            value[0] = static_cast<char>(i);
            sink = quicksilver::crc32c(value);
        });
        const double portable = microseconds_per_call(calls, [&](int i) {
            value[0] = static_cast<char>(i);
            sink = quicksilver::crc32c_portable(value);
        });
        const double copying = microseconds_per_call(calls, [&](int i) {
            value[0] = static_cast<char>(i);
            copy.assign(value);
            sink = static_cast<unsigned char>(copy[size / 2]);
        });
        std::printf("{\"value_size\": %zu, \"crc32c_us\": %.4f, \"portable_us\": %.4f, "
                    "\"copy_us\": %.4f}\n",
                    size, checksum, portable, copying);
    }
}
