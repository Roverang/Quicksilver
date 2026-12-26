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
#include "quicksilver/persistence/wal.h"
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
// Each iteration has two steps. First, every client with a socket event or with
// requests left over executes a bounded number of requests, and a bounded number
// of expired keys is reclaimed. Then the write-ahead log is committed once for all
// of them, and only after that are the replies sent.
class Server {
public:
    // Binds and listens. Throws std::system_error or std::runtime_error. `wal` may be
    // nullptr to run without persistence.
    Server(ServerConfig config, Dispatcher& dispatcher, Store& store, Wal* wal = nullptr);

    std::uint16_t port() const { return port_; }

    // Serves until request_stop(), then flushes pending replies for at most
    // shutdown_grace and closes every connection.
    //
    // Throws if the log fails. Replies that depend on it are then never sent, and
    // the process must exit, because the store is ahead of the log.
    void run();

    // Async-signal-safe and thread-safe.
    void request_stop() noexcept;

private:
    using Clock = std::chrono::steady_clock;

    void open_listener();
    // One iteration of the event loop. Returns false once asked to stop.
    bool run_once();
    // How long the loop may sleep.
    int wait_timeout_ms() const;
    void accept_clients();
    void pause_accepting();
    void add_client(UniqueFd socket);
    void handle_client_event(ClientToken token, std::uint32_t events);
    void resume_runnable_clients();
    void mark_active(Client& client);
    void send_replies();
    // Sends replies, then closes the client if it is finished; otherwise updates
    // its epoll interest and queues it if it is runnable. May destroy `client`.
    void flush_and_settle(Client& client);
    void drain_clients();

    ServerConfig config_;
    Dispatcher& dispatcher_;
    Store& store_;
    Wal* wal_;
    Epoll epoll_;
    UniqueFd listener_;
    UniqueFd stop_event_;
    std::uint16_t port_ = 0;
    ClientTable clients_;
    std::vector<ClientToken> run_queue_;
    std::vector<ClientToken> active_clients_;
    bool accept_paused_ = false;
    Clock::time_point accept_resume_at_;
};

}  // namespace quicksilver
