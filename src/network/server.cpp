#include "quicksilver/network/server.h"

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

namespace quicksilver {

namespace {

// Below 2^32, so they cannot collide with client tokens.
constexpr std::uint64_t kListenerToken = 0;
constexpr std::uint64_t kStopToken = 1;

constexpr std::chrono::milliseconds kAcceptRetryDelay{100};
// Bounds the time spent accepting before existing clients are served again.
constexpr int kMaxAcceptsPerEvent = 64;

// Bounds the delay that a mass expiration adds to each iteration.
constexpr std::size_t kMaxExpirationsPerIteration = 200;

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

std::uint32_t desired_events(const Connection& connection) {
    std::uint32_t events = 0;
    if (connection.wants_read()) {
        events |= EPOLLIN;
    }
    if (connection.wants_write()) {
        events |= EPOLLOUT;
    }
    return events;
}

// Rounded up, so that waiting this long never ends just before `when`.
int milliseconds_until(std::chrono::steady_clock::time_point when) {
    const auto left = when - std::chrono::steady_clock::now();
    return std::max(0, static_cast<int>(std::chrono::ceil<std::chrono::milliseconds>(left).count()));
}

}  // namespace

Server::Server(ServerConfig config, Dispatcher& dispatcher, Store& store, Wal* wal)
    : config_(std::move(config)), dispatcher_(dispatcher), store_(store), wal_(wal) {
    stop_event_ = UniqueFd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
    if (!stop_event_) {
        throw last_error("eventfd");
    }
    open_listener();
    port_ = bound_port(listener_.get());
    epoll_.add(stop_event_.get(), EPOLLIN, kStopToken);
    epoll_.add(listener_.get(), EPOLLIN, kListenerToken);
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
    while (run_once()) {
    }
    drain_clients();
}

int Server::wait_timeout_ms() const {
    if (!run_queue_.empty()) {
        return 0;  // There is work to do; only collect what is ready.
    }
    // With nothing to wait for, waking up every 25 days is harmless.
    std::int64_t timeout = std::numeric_limits<int>::max();
    if (accept_paused_) {
        timeout = milliseconds_until(accept_resume_at_);
    }
    if (const auto expiration = store_.ms_until_next_expiration()) {
        timeout = std::min(timeout, *expiration);
    }
    if (const auto sync = wal_ != nullptr ? wal_->ms_until_sync() : std::nullopt) {
        timeout = std::min(timeout, *sync);
    }
    return static_cast<int>(timeout);
}

bool Server::run_once() {
    bool stop = false;
    for (const epoll_event& event : epoll_.wait(wait_timeout_ms())) {
        if (event.data.u64 == kStopToken) {
            stop = true;  // Still finish this iteration, so executed requests get replies.
        } else if (event.data.u64 == kListenerToken) {
            accept_clients();
        } else {
            handle_client_event(event.data.u64, event.events);
        }
    }
    resume_runnable_clients();
    // If more keys are due, the next wait does not block, so clients and
    // expiration take turns until all are gone.
    store_.remove_expired(kMaxExpirationsPerIteration);

    if (wal_ != nullptr) {
        wal_->commit();
    }
    send_replies();
    if (accept_paused_ && Clock::now() >= accept_resume_at_) {
        accept_paused_ = false;
        epoll_.modify(listener_.get(), EPOLLIN, kListenerToken);
    }
    return !stop;
}

void Server::handle_client_event(ClientToken token, std::uint32_t events) {
    Client* client = clients_.find(token);
    if (client == nullptr) {
        return;  // Closed since the kernel queued this event.
    }
    // Errors and hangups are not interpreted here. The read below, or the write in
    // send_replies(), reports the precise condition.
    if ((events & (EPOLLIN | EPOLLERR | EPOLLHUP)) != 0 && client->connection.wants_read()) {
        client->connection.on_readable();
    }
    mark_active(*client);
}

void Server::resume_runnable_clients() {
    // One turn each. Clients that are still runnable afterwards join the next
    // round, behind whatever epoll reports in the meantime.
    std::vector<ClientToken> round;
    round.swap(run_queue_);
    for (const ClientToken token : round) {
        if (Client* client = clients_.find(token)) {
            client->queued = false;
            if (client->connection.runnable()) {
                client->connection.resume();
            }
            mark_active(*client);
        }
    }
}

void Server::mark_active(Client& client) {
    if (!client.active) {
        client.active = true;
        active_clients_.push_back(client.token);
    }
}

void Server::send_replies() {
    for (const ClientToken token : active_clients_) {
        if (Client* client = clients_.find(token)) {
            client->active = false;
            flush_and_settle(*client);
        }
    }
    active_clients_.clear();
}

void Server::flush_and_settle(Client& client) {
    client.connection.flush();
    if (client.connection.finished()) {
        clients_.erase(client.token);
        return;
    }
    const std::uint32_t events = desired_events(client.connection);
    if (events != client.interest) {
        epoll_.modify(client.connection.fd(), events, client.token);
        client.interest = events;
    }
    if (client.connection.runnable() && !client.queued) {
        client.queued = true;
        run_queue_.push_back(client.token);
    }
}

void Server::pause_accepting() {
    accept_paused_ = true;
    accept_resume_at_ = Clock::now() + kAcceptRetryDelay;
    epoll_.modify(listener_.get(), 0, kListenerToken);
}

void Server::accept_clients() {
    for (int i = 0; i < kMaxAcceptsPerEvent; ++i) {
        UniqueFd client(::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!client) {
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
                // The connection stays queued and the listener stays readable;
                // back off instead of spinning.
                std::fprintf(stderr, "accept: %s; retrying\n", std::strerror(errno));
                pause_accepting();
                return;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            continue;  // Failure of one incoming connection, e.g. ECONNABORTED.
        }
        if (clients_.size() >= config_.max_clients) {
            constexpr char kMessage[] = "-ERR max number of clients reached\r\n";
            [[maybe_unused]] const ssize_t n =
                ::send(client.get(), kMessage, sizeof kMessage - 1, MSG_NOSIGNAL);
            continue;
        }
        const int on = 1;  // Replies are already batched; do not delay them.
        ::setsockopt(client.get(), IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
        add_client(std::move(client));
    }
}

void Server::add_client(UniqueFd socket) {
    Client& client = clients_.insert(Connection(std::move(socket), dispatcher_));
    client.interest = EPOLLIN;
    try {
        epoll_.add(client.connection.fd(), client.interest, client.token);
    } catch (const std::system_error& e) {  // E.g. the per-user watch limit.
        std::fprintf(stderr, "dropping new client: %s\n", e.what());
        clients_.erase(client.token);
    }
}

void Server::drain_clients() {
    const auto deadline = Clock::now() + config_.shutdown_grace;
    listener_.reset();
    epoll_.modify(stop_event_.get(), 0, kStopToken);  // It stays readable.
    for (const ClientToken token : clients_.tokens()) {
        Client* client = clients_.find(token);
        client->connection.begin_close();
        flush_and_settle(*client);
    }
    while (clients_.size() > 0 && Clock::now() < deadline) {
        for (const epoll_event& event : epoll_.wait(milliseconds_until(deadline))) {
            if (Client* client = clients_.find(event.data.u64)) {
                flush_and_settle(*client);
            }
        }
    }
    clients_ = ClientTable();
}

}  // namespace quicksilver
