#include "quicksilver/commands/dispatcher.h"

#include <gtest/gtest.h>

namespace quicksilver {
namespace {

using namespace std::string_literals;

std::int64_t g_now = 0;

class DispatcherTest : public testing::Test {
protected:
    std::string run(Request request) {
        ByteBuffer out;
        dispatcher_.execute(request, out);
        return std::string(out.view());
    }

    void SetUp() override { g_now = 1000; }

    Store store_{0, [] { return g_now; }};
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
             {"GET"}, {"GET", "a", "b"}, {"SET", "k"}, {"DEL"}, {"ECHO"}, {"PING", "a", "b"},
             {"TTL"}, {"EXPIRE", "a"}, {"EXPIRE", "a", "1", "NX"}}) {
        EXPECT_NE(run(request).find("-ERR wrong number of arguments for '"), std::string::npos)
            << request[0];
    }
}

TEST_F(DispatcherTest, UnsupportedSetOptionsDoNotWrite) {
    for (const Request& request : std::vector<Request>{{"SET", "k", "v", "NX"},
                                                       {"SET", "k", "v", "EX"},
                                                       {"SET", "k", "v", "ZZ", "10"},
                                                       {"SET", "k", "v", "EX", "1", "PX", "1"}}) {
        EXPECT_EQ(run(request), "-ERR syntax error\r\n");
    }
    EXPECT_EQ(store_.size(), 0u);
}

TEST_F(DispatcherTest, SetWithExpiration) {
    EXPECT_EQ(run({"SET", "s", "v", "EX", "10"}), "+OK\r\n");
    EXPECT_EQ(run({"SET", "ms", "v", "px", "2500"}), "+OK\r\n");
    EXPECT_EQ(run({"TTL", "s"}), ":10\r\n");
    g_now += 2499;
    EXPECT_EQ(run({"GET", "ms"}), "$1\r\nv\r\n");
    g_now += 1;
    EXPECT_EQ(run({"GET", "ms"}), "$-1\r\n");
    EXPECT_EQ(run({"SET", "s", "v"}), "+OK\r\n");
    EXPECT_EQ(run({"TTL", "s"}), ":-1\r\n");
}

TEST_F(DispatcherTest, ExpireAndTtl) {
    EXPECT_EQ(run({"TTL", "k"}), ":-2\r\n");
    EXPECT_EQ(run({"EXPIRE", "k", "10"}), ":0\r\n");
    run({"SET", "k", "v"});
    EXPECT_EQ(run({"TTL", "k"}), ":-1\r\n");
    EXPECT_EQ(run({"EXPIRE", "k", "10"}), ":1\r\n");
    g_now += 400;
    EXPECT_EQ(run({"TTL", "k"}), ":10\r\n");  // 9.6 s left.
    g_now += 200;
    EXPECT_EQ(run({"TTL", "k"}), ":9\r\n");  // 9.4 s left.
    EXPECT_EQ(run({"EXPIRE", "k", "100"}), ":1\r\n");
    g_now += 50000;
    EXPECT_EQ(run({"TTL", "k"}), ":50\r\n");
    g_now += 50000;
    EXPECT_EQ(run({"TTL", "k"}), ":-2\r\n");
    EXPECT_EQ(run({"DEL", "k"}), ":0\r\n");
}

TEST_F(DispatcherTest, ExpireWithZeroOrNegativeDurationDeletes) {
    for (const char* seconds : {"0", "-1", "-1000"}) {
        run({"SET", "k", "v"});
        EXPECT_EQ(run({"EXPIRE", "k", seconds}), ":1\r\n");
        EXPECT_EQ(run({"GET", "k"}), "$-1\r\n");
    }
}

TEST_F(DispatcherTest, InvalidDurationsChangeNothing) {
    run({"SET", "k", "old", "EX", "100"});
    const std::string not_integer = "-ERR value is not an integer or out of range\r\n";
    const std::string bad_set = "-ERR invalid expire time in 'set' command\r\n";
    const std::string bad_expire = "-ERR invalid expire time in 'expire' command\r\n";
    for (const char* text : {"", "abc", "1.5", " 1", "1 ", "9223372036854775808"}) {
        EXPECT_EQ(run({"SET", "k", "new", "EX", text}), not_integer) << text;
        EXPECT_EQ(run({"EXPIRE", "k", text}), not_integer) << text;
    }
    for (const char* text : {"0", "-1", "9223372036854775807", "-9223372036854775808"}) {
        EXPECT_EQ(run({"SET", "k", "new", "EX", text}), bad_set) << text;
        EXPECT_EQ(run({"SET", "k", "new", "PX", text}), bad_set) << text;
    }
    for (const char* text : {"9223372036854775807", "9223372036854775", "-9223372036854775808"}) {
        EXPECT_EQ(run({"EXPIRE", "k", text}), bad_expire) << text;
    }
    EXPECT_EQ(run({"GET", "k"}), "$3\r\nold\r\n");
    EXPECT_EQ(run({"TTL", "k"}), ":100\r\n");
}

TEST_F(DispatcherTest, AcceptsVeryLongDurations) {
    EXPECT_EQ(run({"SET", "k", "v", "EX", "1000000000000"}), "+OK\r\n");
    EXPECT_EQ(run({"TTL", "k"}), ":1000000000000\r\n");
}

TEST_F(DispatcherTest, SetBeyondTheMemoryLimitFails) {
    Store small(1000);
    Dispatcher dispatcher(small);
    ByteBuffer out;
    Request request = {"SET", "k", std::string(1000, 'x'), "EX", "10"};
    dispatcher.execute(request, out);
    EXPECT_EQ(out.view(), "-OOM key and value exceed the configured memory limit\r\n");
}

TEST_F(DispatcherTest, InfoReportsStatistics) {
    run({"SET", "a", "v"});
    run({"SET", "b", "v", "PX", "10"});
    run({"SET", "c", "v", "EX", "10"});
    g_now += 10;
    run({"GET", "b"});
    const std::string all = run({"INFO"});
    for (const std::string line :
         {"# Memory", "maxmemory:0", "# Stats", "expired_keys:1", "evicted_keys:0",
          "rejected_writes:0", "# Keyspace", "db0:keys=2,expires=1"}) {
        EXPECT_NE(all.find("\n" + line + "\r\n"), std::string::npos) << line << " in\n" << all;
    }
    EXPECT_NE(all.find("\nused_memory_dataset:" + std::to_string(2 * Store::memory_cost("a", "v"))),
              std::string::npos);
    const std::string stats = run({"INFO", "STATS"});
    EXPECT_NE(stats.find("# Stats"), std::string::npos);
    EXPECT_EQ(stats.find("# Memory"), std::string::npos);
    EXPECT_EQ(run({"INFO", "nonsense"}), "$0\r\n\r\n");
}

TEST_F(DispatcherTest, UnknownCommand) {
    EXPECT_EQ(run({"NOPE"}), "-ERR unknown command 'NOPE'\r\n");
    EXPECT_EQ(run({""}), "-ERR unknown command ''\r\n");
    EXPECT_LT(run({std::string(100000, 'x')}).size(), 200u);
}

}  // namespace
}  // namespace quicksilver
