#include "quicksilver/commands/dispatcher.h"

#include <gtest/gtest.h>

namespace quicksilver {
namespace {

using namespace std::string_literals;

class DispatcherTest : public testing::Test {
protected:
    std::string run(Request request) {
        ByteBuffer out;
        dispatcher_.execute(request, out);
        return std::string(out.view());
    }

    Store store_;
    Dispatcher dispatcher_{store_};
};

TEST_F(DispatcherTest, Ping) {
    EXPECT_EQ(run({"PING"}), "+PONG\r\n");
    EXPECT_EQ(run({"PING", "hi"}), "$2\r\nhi\r\n");
}

TEST_F(DispatcherTest, Echo) { EXPECT_EQ(run({"ECHO", "a\0b"s}), "$3\r\na\0b\r\n"s); }

TEST_F(DispatcherTest, SetGetOverwriteDelete) {
    EXPECT_EQ(run({"GET", "k"}), "$-1\r\n");
    EXPECT_EQ(run({"SET", "k", "one"}), "+OK\r\n");
    EXPECT_EQ(run({"GET", "k"}), "$3\r\none\r\n");
    EXPECT_EQ(run({"SET", "k", ""}), "+OK\r\n");
    EXPECT_EQ(run({"GET", "k"}), "$0\r\n\r\n");
    EXPECT_EQ(run({"DEL", "k"}), ":1\r\n");
    EXPECT_EQ(run({"GET", "k"}), "$-1\r\n");
}

TEST_F(DispatcherTest, DelCountsOnlyKeysThatExisted) {
    run({"SET", "a", "1"});
    run({"SET", "b", "2"});
    EXPECT_EQ(run({"DEL", "a", "missing", "b", "a"}), ":2\r\n");
    EXPECT_EQ(store_.size(), 0u);
}

TEST_F(DispatcherTest, KeysDifferingOnlyAfterNulAreDistinct) {
    run({"SET", "k\0a"s, "1"});
    run({"SET", "k\0b"s, "2"});
    EXPECT_EQ(run({"GET", "k\0a"s}), "$1\r\n1\r\n");
}

TEST_F(DispatcherTest, CommandNamesAreCaseInsensitiveButKeysAreNot) {
    EXPECT_EQ(run({"sEt", "Key", "v"}), "+OK\r\n");
    EXPECT_EQ(run({"get", "key"}), "$-1\r\n");
}

TEST_F(DispatcherTest, RejectsWrongArity) {
    for (const Request& request : std::vector<Request>{
             {"GET"}, {"GET", "a", "b"}, {"SET", "k"}, {"DEL"}, {"ECHO"}, {"PING", "a", "b"}}) {
        EXPECT_NE(run(request).find("-ERR wrong number of arguments for '"), std::string::npos)
            << request[0];
    }
}

TEST_F(DispatcherTest, UnsupportedSetOptionsDoNotWrite) {
    EXPECT_EQ(run({"SET", "k", "v", "EX", "10"}), "-ERR syntax error\r\n");
    EXPECT_EQ(store_.size(), 0u);
}

TEST_F(DispatcherTest, UnknownCommand) {
    EXPECT_EQ(run({"NOPE"}), "-ERR unknown command 'NOPE'\r\n");
    EXPECT_EQ(run({""}), "-ERR unknown command ''\r\n");
    EXPECT_LT(run({std::string(100000, 'x')}).size(), 200u);
}

}  // namespace
}  // namespace quicksilver
