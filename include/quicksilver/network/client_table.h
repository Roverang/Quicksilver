#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "quicksilver/network/connection.h"

namespace quicksilver {

// Identifies one client for the lifetime of the process: a generation number in
// the upper 32 bits and the descriptor in the lower 32.
//
// The kernel reuses descriptor numbers immediately, so a descriptor alone cannot
// tell whether an event or a queued task was meant for the client that holds it
// now or for one that has since gone. Generations start at 1, so values below
// 2^32 are never client tokens.
using ClientToken = std::uint64_t;

struct Client {
    Client(Connection c, ClientToken t) : connection(std::move(c)), token(t) {}

    Connection connection;
    const ClientToken token;
    std::uint32_t interest = 0;  // Events currently registered with epoll.
    bool queued = false;         // Waiting in the server's run queue.
    bool active = false;         // Had a turn in this iteration of the loop.
};

// Owns all clients, indexed by descriptor. insert, find and erase are O(1).
class ClientTable {
public:
    // The reference stays valid until the client is erased.
    Client& insert(Connection connection);
    // Returns nullptr if that client is gone, even if its descriptor is in use.
    Client* find(ClientToken token) const;
    // Destroys the client and closes its socket.
    void erase(ClientToken token);

    std::size_t size() const { return size_; }
    std::vector<ClientToken> tokens() const;

private:
    std::vector<std::unique_ptr<Client>> by_fd_;
    std::size_t size_ = 0;
    std::uint32_t last_generation_ = 0;
};

}  // namespace quicksilver
