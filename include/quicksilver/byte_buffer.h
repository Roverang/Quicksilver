#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace quicksilver {

// FIFO byte queue used for both socket directions. Consuming from the front
// advances an offset; the storage is compacted only once at least half of it is
// dead, so appends and consumes are amortized O(1) per byte.
class ByteBuffer {
public:
    void append(std::string_view bytes) { data_.append(bytes); }
    void append(char c) { data_.push_back(c); }

    // Discards n bytes from the front. Requires n <= size().
    void consume(std::size_t n);
    void clear();

    // Invalidated by any non-const call.
    std::string_view view() const {
        return std::string_view(data_).substr(head_);
    }
    std::size_t size() const { return data_.size() - head_; }
    bool empty() const { return size() == 0; }

private:
    std::string data_;
    std::size_t head_ = 0;
};

}  // namespace quicksilver
