#include "quicksilver/protocol/resp_writer.h"

#include <gtest/gtest.h>

#include <limits>
#include <string>

namespace quicksilver {
namespace {

using namespace std::string_literals;

TEST(RespWriter, EncodesEveryReplyType) {
    ByteBuffer out;
    resp::write_simple_string(out, "OK");
    resp::write_error(out, "ERR bad");
    resp::write_integer(out, -7);
    resp::write_integer(out, std::numeric_limits<long long>::min());
    resp::write_bulk_string(out, "a\0\r\nb"s);
    resp::write_bulk_string(out, "");
    resp::write_null(out);
    EXPECT_EQ(out.view(),
              "+OK\r\n-ERR bad\r\n:-7\r\n:-9223372036854775808\r\n"
              "$5\r\na\0\r\nb\r\n$0\r\n\r\n$-1\r\n"s);
}

TEST(RespWriter, LineRepliesCannotBeSplitByEmbeddedNewlines) {
    ByteBuffer out;
    resp::write_error(out, "ERR x\r\n+OK");
    EXPECT_EQ(out.view(), "-ERR x  +OK\r\n");
}

}  // namespace
}  // namespace quicksilver
