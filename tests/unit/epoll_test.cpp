#include "quicksilver/network/epoll.h"

#include <gtest/gtest.h>
#include <sys/socket.h>

#include <system_error>
#include <vector>

namespace quicksilver {
namespace {

class EpollTest : public testing::Test {
protected:
    void SetUp() override {
        int fds[2];
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0);
        socket_ = UniqueFd(fds[0]);
        peer_ = UniqueFd(fds[1]);
    }

    std::vector<epoll_event> wait() {
        const Epoll::Batch batch = epoll_.wait(0);
        return {batch.begin(), batch.end()};
    }

    Epoll epoll_;
    UniqueFd socket_;
    UniqueFd peer_;
};

constexpr std::uint64_t kToken = 0xfeedfacecafebeefULL;

TEST_F(EpollTest, ReportsUnconsumedInputEveryTime) {
    epoll_.add(socket_.get(), EPOLLIN, kToken);
    EXPECT_TRUE(wait().empty());
    ASSERT_EQ(::send(peer_.get(), "x", 1, 0), 1);
    for (int i = 0; i < 3; ++i) {  // Level-triggered.
        const auto events = wait();
        ASSERT_EQ(events.size(), 1u);
        EXPECT_EQ(events[0].data.u64, kToken);
        EXPECT_EQ(events[0].events, static_cast<std::uint32_t>(EPOLLIN));
    }
}

TEST_F(EpollTest, ModifyChangesInterest) {
    epoll_.add(socket_.get(), EPOLLIN, kToken);
    epoll_.modify(socket_.get(), EPOLLIN | EPOLLOUT, kToken);
    ASSERT_EQ(wait().size(), 1u);
    epoll_.modify(socket_.get(), 0, kToken);
    EXPECT_TRUE(wait().empty());
}

TEST_F(EpollTest, HangupIsReportedWithoutBeingRequested) {
    epoll_.add(socket_.get(), 0, kToken);
    peer_.reset();
    const auto events = wait();
    ASSERT_EQ(events.size(), 1u);
    EXPECT_NE(events[0].events & EPOLLHUP, 0u);
}

TEST_F(EpollTest, ClosingADescriptorUnregistersIt) {
    epoll_.add(socket_.get(), EPOLLOUT, kToken);
    ASSERT_EQ(wait().size(), 1u);
    socket_.reset();
    EXPECT_TRUE(wait().empty());
}

TEST_F(EpollTest, FailuresThrow) {
    EXPECT_THROW(epoll_.add(-1, EPOLLIN, kToken), std::system_error);
    EXPECT_THROW(epoll_.modify(socket_.get(), EPOLLIN, kToken), std::system_error);
}

}  // namespace
}  // namespace quicksilver
