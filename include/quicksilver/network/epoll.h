#pragma once

#include <sys/epoll.h>

#include <array>
#include <cstddef>
#include <cstdint>

#include "quicksilver/network/unique_fd.h"

namespace quicksilver {

// A level-triggered epoll instance. Every registration carries a caller-chosen
// token that is returned with its events.
//
// There is no remove(): closing a descriptor unregisters it, provided it has not
// been duplicated, which Quicksilver never does.
class Epoll {
public:
    static constexpr std::size_t kMaxEventsPerWait = 256;

    // The result of one wait, valid until the next.
    struct Batch {
        const epoll_event* first;
        const epoll_event* last;
        const epoll_event* begin() const { return first; }
        const epoll_event* end() const { return last; }
    };

    // All throw std::system_error on failure.
    Epoll();
    void add(int fd, std::uint32_t events, std::uint64_t token);
    void modify(int fd, std::uint32_t events, std::uint64_t token);
    // Waits up to timeout_ms (-1: forever). A signal yields an empty batch.
    Batch wait(int timeout_ms);

private:
    void control(int operation, int fd, std::uint32_t events, std::uint64_t token);

    UniqueFd epoll_;
    std::array<epoll_event, kMaxEventsPerWait> events_{};
};

}  // namespace quicksilver
