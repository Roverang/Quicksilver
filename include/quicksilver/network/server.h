#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <string>

#include "quicksilver/commands/dispatcher.h"
#include "quicksilver/network/connection.h"
#include "quicksilver/network/unique_fd.h"

namespace quicksilver {

struct ServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 6379;  // 0 lets the kernel choose; see Server::port().
    std::size_t max_clients = 1000;
    std::chrono::milliseconds shutdown_grace{2000};
};

// Single-threaded TCP server multiplexing clients with poll(2).
class Server {
public:
    // Binds and listens. Throws std::system_error or std::runtime_error.
    Server(ServerConfig config, Dispatcher& dispatcher);

    std::uint16_t port() const { return port_; }

    // Serves until request_stop(), then flushes pending replies for at most
    // shutdown_grace and closes every connection.
    void run();

    // Async-signal-safe and thread-safe.
    void request_stop() noexcept;

private:
    void open_listener();
    void accept_clients();
    void drain_connections();
    // Waits for and handles one batch of events. Returns false if stopping.
    bool poll_once();

    ServerConfig config_;
    Dispatcher& dispatcher_;
    UniqueFd listener_;
    UniqueFd stop_event_;
    std::uint16_t port_ = 0;
    std::list<Connection> connections_;
    bool accept_paused_ = false;
};

}  // namespace quicksilver
