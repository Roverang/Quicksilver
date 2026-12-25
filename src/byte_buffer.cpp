#include "quicksilver/byte_buffer.h"

#include <cassert>

namespace quicksilver {

namespace {
// An idle connection should not pin the memory of its largest past request.
constexpr std::size_t kMaxRetainedCapacity = 64 * 1024;
}  // namespace

void ByteBuffer::consume(std::size_t n) {
    assert(n <= size());
    head_ += n;
    if (head_ == data_.size()) {
        clear();
    } else if (head_ >= data_.size() - head_) {
        data_.erase(0, head_);
        head_ = 0;
    }
}

void ByteBuffer::clear() {
    head_ = 0;
    if (data_.capacity() > kMaxRetainedCapacity) {
        std::string().swap(data_);
    } else {
        data_.clear();
    }
}

}  // namespace quicksilver
