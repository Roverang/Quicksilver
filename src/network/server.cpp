#include "quicksilver/network/server.h"

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace quicksilver {

namespace {

constexpr int kAcceptRetryMs = 100;
// Bounds the time spent accepting before existing clients are served again.
constexpr int kMaxAcceptsPerEvent = 64;

std::system_error last_error(const std::string& what) {
    return std::system_error(errno, std::generic_category(), what);
}

std::uint16_t bound_port(int fd) {
    sockaddr_storage address{};
    socklen_t length = sizeof address;
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&address), &length) < 0) {
        throw last_error("getsockname");
    }
    if (address.ss_family == AF_INET6) {
        return ntohs(reinterpret_cast<const sockaddr_in6*>(&address)->sin6_port);
    }
    return ntohs(reinterpret_cast<const sockaddr_in*>(&address)->sin_port);
}

// poll() that treats a signal as "no events" rather than an error.
void poll_or_throw(std::vector<pollfd>& fds, int timeout_ms) {
    if (::poll(fds.data(), fds.size(), timeout_ms) < 0) {
        if (errno != EINTR) {
            throw last_error("poll");
        }
        for (pollfd& p : fds) {
            p.revents = 0;
        }
    }
}

pollfd interest(const Connection& connection) {
    short events = 0;
    if (connection.wants_read()) {
        events |= POLLIN;
    }
    if (connection.wants_write()) {
        events |= POLLOUT;
    }
    return {connection.fd(), events, 0};
}

// Errors and hangups are delivered to the I/O handlers, whose system calls then
// report the precise condition.
void handle_events(Connection& connection, short revents) {
    if (revents == 0 && connection.runnable()) {
        connection.resume();
        return;
    }
    if ((revents & (POLLIN | POLLHUP | POLLERR)) != 0 && connection.wants_read()) {
        connection.on_readable();
    }
    if ((revents & (POLLOUT | POLLHUP | POLLERR)) != 0 && connection.wants_write()) {
        connection.on_writable();
    }
}

}  // namespace

Server::Server(ServerConfig config, Dispatcher& dispatcher)
    : config_(std::move(config)), dispatcher_(dispatcher) {
    stop_event_ = UniqueFd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (!stop_event_) {
        throw last_error("eventfd");
    }
    open_listener();
    port_ = bound_port(listener_.get());
}

void Server::open_listener() {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
    addrinfo* raw = nullptr;
    const std::string service = std::to_string(config_.port);
    const int rc = ::getaddrinfo(config_.host.c_str(), service.c_str(), &hints, &raw);
    if (rc != 0) {
        throw std::runtime_error("cannot resolve '" + config_.host + "': " + ::gai_strerror(rc));
    }
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(raw, ::freeaddrinfo);

    int error = 0;
    for (const addrinfo* a = addresses.get(); a != nullptr; a = a->ai_next) {
        UniqueFd fd(::socket(a->ai_family, a->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                             a->ai_protocol));
        const int on = 1;
        // SO_REUSEADDR allows an immediate restart while old connections are in
        // TIME_WAIT; it does not allow two live listeners on Linux.
        if (fd && ::setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) == 0 &&
            ::bind(fd.get(), a->ai_addr, a->ai_addrlen) == 0 &&
            ::listen(fd.get(), SOMAXCONN) == 0) {
            listener_ = std::move(fd);
            return;
        }
        error = errno;
    }
    throw std::system_error(error, std::generic_category(),
                            "cannot listen on " + config_.host + ":" + service);
}

void Server::request_stop() noexcept {
    const int saved_errno = errno;
    const std::uint64_t one = 1;
    // Can only fail if the counter is saturated, i.e. a stop is already pending.
    [[maybe_unused]] const ssize_t n = ::write(stop_event_.get(), &one, sizeof one);
    errno = saved_errno;
}

void Server::run() {
    while (poll_once()) {
    }
    drain_connections();
}

bool Server::poll_once() {
    // Rebuilt every iteration: O(clients), as is poll itself. Phase 3's epoll
    // removes both costs.
    std::vector<pollfd> fds;
    fds.reserve(connections_.size() + 2);
    fds.push_back({stop_event_.get(), POLLIN, 0});
    fds.push_back({accept_paused_ ? -1 : listener_.get(), POLLIN, 0});  // poll skips -1.
    int timeout_ms = accept_paused_ ? kAcceptRetryMs : -1;
    for (const Connection& connection : connections_) {
        fds.push_back(interest(connection));
        if (connection.runnable()) {
            timeout_ms = 0;
        }
    }

    poll_or_throw(fds, timeout_ms);
    accept_paused_ = false;
    if (fds[0].revents != 0) {
        return false;
    }

    std::size_t i = 2;
    for (auto it = connections_.begin(); it != connections_.end(); ++i) {
        handle_events(*it, fds[i].revents);
        it = it->finished() ? connections_.erase(it) : std::next(it);
    }
    // Last, because it appends to connections_, which must match fds above.
    if (fds[1].revents != 0) {
        accept_clients();
    }
    return true;
}

void Server::accept_clients() {
    for (int i = 0; i < kMaxAcceptsPerEvent; ++i) {
        UniqueFd client(::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!client) {
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
                // The connection stays queued and the listener stays readable;
                // back off instead of spinning.
                std::fprintf(stderr, "accept: %s; retrying\n", std::strerror(errno));
                accept_paused_ = true;
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            continue;  // Failure of one incoming connection, e.g. ECONNABORTED.
        }
        if (connections_.size() >= config_.max_clients) {
            constexpr char kMessage[] = "-ERR max number of clients reached\r\n";
            [[maybe_unused]] const ssize_t n =
                ::send(client.get(), kMessage, sizeof kMessage - 1, MSG_NOSIGNAL);
            continue;
        }
        const int on = 1;  // Replies are already batched; do not delay them.
        ::setsockopt(client.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        connections_.emplace_back(std::move(client), dispatcher_);
    }
}

void Server::drain_connections() {
    using Clock = std::chrono::steady_clock;
    listener_.reset();
    const auto deadline = Clock::now() + config_.shutdown_grace;
    for (Connection& connection : connections_) {
        connection.begin_close();
    }
    for (;;) {
        connections_.remove_if([](const Connection& c) { return c.finished(); });
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (connections_.empty() || left.count() <= 0) {
            break;
        }
        std::vector<pollfd> fds;
        for (const Connection& connection : connections_) {
            fds.push_back(interest(connection));
        }
        poll_or_throw(fds, static_cast<int>(left.count()));
        std::size_t i = 0;
        for (Connection& connection : connections_) {
            handle_events(connection, fds[i++].revents);
        }
    }
    connections_.clear();
}

}  // namespace quicksilver
