#include "quicksilver/network/connection.h"

#include <gtest/gtest.h>
#include <sys/socket.h>

#include <memory>
#include <string>

namespace quicksilver {
namespace {

std::string encode(const Request& request) {
    std::string wire = "*" + std::to_string(request.size()) + "\r\n";
    for (const std::string& arg : request) {
        wire += "$" + std::to_string(arg.size()) + "\r\n" + arg + "\r\n";
    }
    return wire;
}

// Drives a Connection over a socketpair, playing both event loop and client.
class ConnectionTest : public testing::Test {
protected:
    void SetUp() override {
        int fds[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0);
        const int small = 4096;  // Forces partial writes.
        ASSERT_EQ(::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof small), 0);
        peer_ = UniqueFd(fds[1]);
        connection_ = std::make_unique<Connection>(UniqueFd(fds[0]), dispatcher_);
    }

    void send(const std::string& bytes) {
        ASSERT_EQ(::send(peer_.get(), bytes.data(), bytes.size(), 0),
                  static_cast<ssize_t>(bytes.size()));
    }

    void read_turn() {
        connection_->on_readable();
        connection_->flush();
    }
    void resume_turn() {
        connection_->resume();
        connection_->flush();
    }

    // Reads whatever is available without letting the connection run.
    std::string receive() {
        std::string result;
        char chunk[4096];
        ssize_t n = 0;
        while ((n = ::recv(peer_.get(), chunk, sizeof chunk, 0)) > 0) {
            result.append(chunk, static_cast<std::size_t>(n));
        }
        return result;
    }

    // Alternates client reads with turns until the connection is idle.
    std::string receive_all() {
        std::string result = receive();
        while (connection_->wants_write() || connection_->runnable()) {
            resume_turn();
            result += receive();
        }
        return result;
    }

    Store store_;
    Dispatcher dispatcher_{store_};
    UniqueFd peer_;
    std::unique_ptr<Connection> connection_;
};

TEST_F(ConnectionTest, AnswersPipelinedRequestsInOrder) {
    send(encode({"SET", "k", "v"}) + encode({"GET", "k"}) + encode({"DEL", "k"}) +
         encode({"GET", "k"}));
    read_turn();
    EXPECT_EQ(receive(), "+OK\r\n$1\r\nv\r\n:1\r\n$-1\r\n");
    EXPECT_FALSE(connection_->finished());
}

TEST_F(ConnectionTest, SendsNothingBeforeFlush) {
    send(encode({"SET", "k", "v"}));
    connection_->on_readable();
    EXPECT_EQ(store_.size(), 1u);
    EXPECT_EQ(receive(), "");
    EXPECT_TRUE(connection_->wants_write());
    connection_->flush();
    EXPECT_EQ(receive(), "+OK\r\n");
}

TEST_F(ConnectionTest, SpuriousReadinessIsHarmless) {
    read_turn();
    EXPECT_TRUE(connection_->wants_read());
    EXPECT_FALSE(connection_->finished());
}

TEST_F(ConnectionTest, ResumesPartialWrites) {
    const std::string value(500000, 'x');
    store_.set("big", value);
    send(encode({"GET", "big"}));
    read_turn();
    ASSERT_TRUE(connection_->wants_write()) << "expected the socket buffer to fill";
    EXPECT_EQ(receive_all(), "$500000\r\n" + value + "\r\n");
}

TEST_F(ConnectionTest, StopsExecutingWhilePeerDoesNotReadThenResumes) {
    const std::string value(300000, 'x');
    store_.set("big", value);
    std::string wire;
    for (int i = 0; i < 100; ++i) {
        wire += encode({"GET", "big"});
    }
    send(wire);
    read_turn();
    EXPECT_FALSE(connection_->wants_read());
    EXPECT_LT(connection_->pending_output(), Connection::kOutputHighWater + 300020);

    std::string expected;
    for (int i = 0; i < 100; ++i) {
        expected += "$300000\r\n" + value + "\r\n";
    }
    EXPECT_TRUE(receive_all() == expected);
    EXPECT_TRUE(connection_->wants_read());
}

TEST_F(ConnectionTest, StaysRunnableWhenOneWriteDrainsAllStalledOutput) {
    // With a high-water mark of one byte every reply stalls execution, and every
    // flush then empties the buffer. No socket event would restart the
    // connection at that point, so it must report itself runnable.
    int fds[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0);
    peer_ = UniqueFd(fds[1]);
    connection_ = std::make_unique<Connection>(UniqueFd(fds[0]), dispatcher_, ParserLimits{}, 1);
    send(encode({"PING"}) + encode({"PING"}) + encode({"PING"}));
    read_turn();
    EXPECT_EQ(receive(), "+PONG\r\n");
    EXPECT_TRUE(connection_->runnable());
    EXPECT_FALSE(connection_->wants_read());
    EXPECT_EQ(receive_all(), "+PONG\r\n+PONG\r\n");
    EXPECT_TRUE(connection_->wants_read());
}

TEST_F(ConnectionTest, OneTurnExecutesABoundedNumberOfRequests) {
    constexpr int kTurns = 3;
    constexpr int kRequests = kTurns * Connection::kMaxRequestsPerTurn;
    std::string wire;
    for (int i = 0; i < kRequests; ++i) {
        wire += encode({"SET", std::to_string(i), "v"});
    }
    send(wire);
    read_turn();
    for (int turn = 1; turn <= kTurns; ++turn) {
        receive();
        ASSERT_EQ(store_.size(), static_cast<std::size_t>(turn * Connection::kMaxRequestsPerTurn));
        ASSERT_TRUE(connection_->runnable());
        resume_turn();
    }
    EXPECT_FALSE(connection_->runnable());
    EXPECT_TRUE(connection_->wants_read());
}

TEST_F(ConnectionTest, StalledRequestsStillRunAfterPeerHalfCloses) {
    store_.set("big", std::string(600000, 'x'));
    std::string wire;
    for (int i = 0; i < 10; ++i) {
        wire += encode({"GET", "big"});
    }
    send(wire);
    ASSERT_EQ(::shutdown(peer_.get(), SHUT_WR), 0);
    read_turn();
    std::string received;
    while (!connection_->finished()) {
        ASSERT_TRUE(connection_->wants_read() || connection_->wants_write() ||
                    connection_->runnable());
        if (connection_->wants_write() || connection_->runnable()) {
            resume_turn();
        } else {
            read_turn();
        }
        received += receive();
    }
    EXPECT_EQ(received.size(), 10 * (600000 + std::string("$600000\r\n\r\n").size()));
}

TEST_F(ConnectionTest, RepliesToProtocolErrorThenFinishes) {
    send(encode({"PING"}) + "garbage" + encode({"SET", "k", "v"}));
    read_turn();
    EXPECT_EQ(receive(), "+PONG\r\n-ERR Protocol error: expected '*', got 'g'\r\n");
    EXPECT_TRUE(connection_->finished());
    EXPECT_EQ(store_.size(), 0u);
}

TEST_F(ConnectionTest, TruncatedRequestIsNotExecutedOnDisconnect) {
    const std::string wire = encode({"SET", "k", "v"});
    send(wire.substr(0, wire.size() - 1));
    read_turn();
    peer_.reset();
    read_turn();
    EXPECT_TRUE(connection_->finished());
    EXPECT_EQ(store_.size(), 0u);
}

TEST_F(ConnectionTest, FinishesWhenPeerVanishesWithOutputPending) {
    store_.set("big", std::string(500000, 'x'));
    send(encode({"GET", "big"}));
    read_turn();
    ASSERT_FALSE(connection_->finished());
    peer_.reset();
    resume_turn();
    EXPECT_TRUE(connection_->finished());
}

TEST_F(ConnectionTest, BeginCloseFlushesPendingReplies) {
    store_.set("big", std::string(500000, 'x'));
    send(encode({"GET", "big"}));
    read_turn();
    connection_->begin_close();
    EXPECT_FALSE(connection_->wants_read());
    EXPECT_FALSE(connection_->finished());
    EXPECT_EQ(receive_all().size(), 500000 + std::string("$500000\r\n\r\n").size());
    EXPECT_TRUE(connection_->finished());
}

}  // namespace
}  // namespace quicksilver
