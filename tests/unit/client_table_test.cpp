#include "quicksilver/network/client_table.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/socket.h>

namespace quicksilver {
namespace {

class ClientTableTest : public testing::Test {
protected:
    // Returns a connection whose peer end is already closed.
    Connection connect() {
        int fds[2];
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0);
        ::close(fds[1]);
        return Connection(UniqueFd(fds[0]), dispatcher_);
    }

    Store store_;
    Dispatcher dispatcher_{store_};
    ClientTable table_;
};

TEST_F(ClientTableTest, FindsClientsByToken) {
    Client& a = table_.insert(connect());
    Client& b = table_.insert(connect());
    EXPECT_NE(a.token, b.token);
    EXPECT_EQ(table_.find(a.token), &a);
    EXPECT_EQ(table_.find(b.token), &b);
    EXPECT_EQ(table_.size(), 2u);
    EXPECT_EQ(table_.tokens().size(), 2u);
}

TEST_F(ClientTableTest, OldTokenDoesNotMatchNewClientOnTheSameDescriptor) {
    Client& old_client = table_.insert(connect());
    const ClientToken old_token = old_client.token;
    const int fd = old_client.connection.fd();
    table_.erase(old_token);

    Client& new_client = table_.insert(connect());
    ASSERT_EQ(new_client.connection.fd(), fd) << "the kernel hands out the lowest free number";
    EXPECT_EQ(table_.find(old_token), nullptr);
    table_.erase(old_token);  // Must not remove the new client either.
    EXPECT_EQ(table_.find(new_client.token), &new_client);
    EXPECT_EQ(table_.size(), 1u);
}

TEST_F(ClientTableTest, SmallAndUnknownTokensAreNeverClients) {
    const int fd = table_.insert(connect()).connection.fd();
    EXPECT_EQ(table_.find(static_cast<ClientToken>(fd)), nullptr);
    EXPECT_EQ(table_.find((ClientToken{1} << 32) | 1000000), nullptr);
}

TEST_F(ClientTableTest, EraseClosesTheSocket) {
    Client& client = table_.insert(connect());
    const int fd = client.connection.fd();
    table_.erase(client.token);
    EXPECT_EQ(::fcntl(fd, F_GETFD), -1);
}

}  // namespace
}  // namespace quicksilver
