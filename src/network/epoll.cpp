#include "quicksilver/network/epoll.h"

#include <cerrno>
#include <system_error>

namespace quicksilver {

Epoll::Epoll() : epoll_(::epoll_create1(EPOLL_CLOEXEC)) {
    if (!epoll_) {
        throw std::system_error(errno, std::generic_category(), "epoll_create1");
    }
}

void Epoll::add(int fd, std::uint32_t events, std::uint64_t token) {
    control(EPOLL_CTL_ADD, fd, events, token);
}

void Epoll::modify(int fd, std::uint32_t events, std::uint64_t token) {
    control(EPOLL_CTL_MOD, fd, events, token);
}

void Epoll::control(int operation, int fd, std::uint32_t events, std::uint64_t token) {
    epoll_event event{};
    event.events = events;
    event.data.u64 = token;
    if (::epoll_ctl(epoll_.get(), operation, fd, &event) < 0) {
        throw std::system_error(errno, std::generic_category(), "epoll_ctl");
    }
}

Epoll::Batch Epoll::wait(int timeout_ms) {
    const int count = ::epoll_wait(epoll_.get(), events_.data(),
                                   static_cast<int>(events_.size()), timeout_ms);
    if (count < 0) {
        if (errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "epoll_wait");
        }
        return {events_.data(), events_.data()};
    }
    return {events_.data(), events_.data() + count};
}

}  // namespace quicksilver
