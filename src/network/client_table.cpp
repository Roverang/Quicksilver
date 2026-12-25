#include "quicksilver/network/client_table.h"

#include <cassert>
#include <utility>

namespace quicksilver {

Client& ClientTable::insert(Connection connection) {
    const auto fd = static_cast<std::uint32_t>(connection.fd());
    if (fd >= by_fd_.size()) {
        by_fd_.resize(fd + 1);
    }
    assert(by_fd_[fd] == nullptr);
    if (++last_generation_ == 0) {
        ++last_generation_;
    }
    const ClientToken token = (static_cast<ClientToken>(last_generation_) << 32) | fd;
    by_fd_[fd] = std::make_unique<Client>(std::move(connection), token);
    ++size_;
    return *by_fd_[fd];
}

Client* ClientTable::find(ClientToken token) const {
    const auto fd = static_cast<std::uint32_t>(token);
    if (fd >= by_fd_.size() || by_fd_[fd] == nullptr || by_fd_[fd]->token != token) {
        return nullptr;
    }
    return by_fd_[fd].get();
}

void ClientTable::erase(ClientToken token) {
    if (Client* client = find(token)) {
        by_fd_[static_cast<std::uint32_t>(client->token)].reset();
        --size_;
    }
}

std::vector<ClientToken> ClientTable::tokens() const {
    std::vector<ClientToken> result;
    result.reserve(size_);
    for (const auto& client : by_fd_) {
        if (client != nullptr) {
            result.push_back(client->token);
        }
    }
    return result;
}

}  // namespace quicksilver
