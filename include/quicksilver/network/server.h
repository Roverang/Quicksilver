#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "quicksilver/commands/dispatcher.h"
#include "quicksilver/network/client_table.h"
#include "quicksilver/network/epoll.h"
#include "quicksilver/network/unique_fd.h"
#include "quicksilver/storage/store.h"

namespace quicksilver {

struct ServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 6379;  // 0 lets the kernel choose; see Server::port().
    std::size_t max_clients = 1000;
    std::chrono::milliseconds shutdown_grace{2000};
};

// Single-threaded TCP server multiplexing clients with level-triggered epoll.
//
// Each iteration gives one turn to every client with a socket event and to every
// client with requests left over from its previous turn, and then reclaims a
// bounded number of expired keys.
class Server {
public:
    // Binds and listens. Throws std::system_error or std::runtime_error.
    Server(ServerConfig config, Dispatcher& dispatcher, Store& store);

    std::uint16_t port() const { return port_; }

    // Serves until request_stop(), then flushes pending replies for at most
    // shutdown_grace and closes every connection.
    void run();

    // Async-signal-safe and thread-safe.
    void request_stop() noexcept;

private:
    using Clock = std::chrono::steady_clock;

    void open_listener();
    // One iteration of the event loop. Returns false once asked to stop.
    bool run_once();
    // How long the loop may sleep: -1 for indefinitely, 0 for not at all.
    int wait_timeout_ms() const;
    void accept_clients();
    void pause_accepting();
    void add_client(UniqueFd socket);
    void handle_client_event(ClientToken token, std::uint32_t events);
    void resume_runnable_clients();
    // Closes the client if it is finished; otherwise updates its epoll interest
    // and queues it if it is runnable. May destroy `client`.
    void after_turn(Client& client);
    void drain_clients();

    ServerConfig config_;
    Dispatcher& dispatcher_;
    Store& store_;
    Epoll epoll_;
    UniqueFd listener_;
    UniqueFd stop_event_;
    std::uint16_t port_ = 0;
    ClientTable clients_;
    std::vector<ClientToken> run_queue_;
    bool accept_paused_ = false;
    Clock::time_point accept_resume_at_;
};

}  // namespace quicksilver
