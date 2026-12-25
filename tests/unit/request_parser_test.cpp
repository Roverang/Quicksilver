#include "quicksilver/protocol/request_parser.h"

#include <gtest/gtest.h>

#include <ostream>
#include <string>
#include <vector>

namespace quicksilver {
namespace {

using Status = RequestParser::Status;
using namespace std::string_literals;

TEST(RequestParser, ParsesOneRequest) {
    RequestParser parser;
    ByteBuffer in;
    Request request;
    in.append("*2\r\n$4\r\nECHO\r\n$2\r\nhi\r\n");
    ASSERT_EQ(parser.next(in, request), Status::kComplete);
    EXPECT_EQ(request, (Request{"ECHO", "hi"}));
    EXPECT_TRUE(in.empty());
    EXPECT_EQ(parser.next(in, request), Status::kIncomplete);
}

TEST(RequestParser, ArgumentsAreBinarySafe) {
    RequestParser parser;
    ByteBuffer in;
    Request request;
    const std::string binary = "\0\r\n$3\r\n\xff*"s;
    in.append("*2\r\n$0\r\n\r\n$" + std::to_string(binary.size()) + "\r\n" + binary + "\r\n");
    ASSERT_EQ(parser.next(in, request), Status::kComplete);
    EXPECT_EQ(request, (Request{"", binary}));
}

TEST(RequestParser, AcceptsEveryPossibleSplitPoint) {
    const std::string wire = "*3\r\n$3\r\nSET\r\n$1\r\nk\r\n$4\r\n\r\n\r\n\r\n*1\r\n$4\r\nPING\r\n";
    for (std::size_t split = 0; split <= wire.size(); ++split) {
        RequestParser parser;
        ByteBuffer in;
        Request request;
        std::vector<Request> parsed;
        for (const std::string& part : {wire.substr(0, split), wire.substr(split)}) {
            in.append(part);
            Status status;
            while ((status = parser.next(in, request)) == Status::kComplete) {
                parsed.push_back(request);
            }
            ASSERT_EQ(status, Status::kIncomplete) << "split " << split;
        }
        EXPECT_EQ(parsed, (std::vector<Request>{{"SET", "k", "\r\n\r\n"}, {"PING"}}));
    }
}

TEST(RequestParser, AcceptsOneByteAtATime) {
    RequestParser parser;
    ByteBuffer in;
    Request request;
    const std::string wire = "*2\r\n$3\r\nGET\r\n$3\r\nkey\r\n";
    for (std::size_t i = 0; i < wire.size(); ++i) {
        in.append(wire[i]);
        ASSERT_EQ(parser.next(in, request),
                  i + 1 == wire.size() ? Status::kComplete : Status::kIncomplete);
    }
    EXPECT_EQ(request, (Request{"GET", "key"}));
}

TEST(RequestParser, IgnoresEmptyAndNullArrays) {
    RequestParser parser;
    ByteBuffer in;
    Request request;
    in.append("*0\r\n*-1\r\n*1\r\n$4\r\nPING\r\n");
    ASSERT_EQ(parser.next(in, request), Status::kComplete);
    EXPECT_EQ(request, Request{"PING"});
}

struct Malformed {
    std::string wire;
    std::string error;
};

// Keeps raw protocol bytes out of test listings.
void PrintTo(const Malformed& m, std::ostream* os) { *os << m.error; }

class RequestParserMalformed : public testing::TestWithParam<Malformed> {};

TEST_P(RequestParserMalformed, FailsPermanently) {
    ParserLimits limits;
    limits.max_args = 4;
    limits.max_bulk_bytes = 10;
    limits.max_request_bytes = 15;
    RequestParser parser(limits);
    ByteBuffer in;
    Request request;
    in.append(GetParam().wire);
    ASSERT_EQ(parser.next(in, request), Status::kError);
    EXPECT_EQ(parser.error(), GetParam().error);
    in.clear();
    in.append("*1\r\n$4\r\nPING\r\n");
    EXPECT_EQ(parser.next(in, request), Status::kError);
}

INSTANTIATE_TEST_SUITE_P(
    Cases, RequestParserMalformed,
    testing::Values(
        Malformed{"PING\r\n", "expected '*', got 'P'"},
        Malformed{"\x01", "expected '*', got byte 1"},
        Malformed{"*x\r\n", "invalid multibulk length"},
        Malformed{"*\r\n", "invalid multibulk length"},
        Malformed{"*1 \r\n", "invalid multibulk length"},
        Malformed{"*1\rX", "invalid multibulk length"},
        Malformed{"*5\r\n", "invalid multibulk length"},
        Malformed{"*99999999999999999999\r\n", "invalid multibulk length"},
        Malformed{"*" + std::string(100, '1'), "invalid multibulk length"},
        Malformed{"*1\r\n:4\r\n", "expected '$', got ':'"},
        Malformed{"*1\r\n$-1\r\n", "invalid bulk length"},
        Malformed{"*1\r\n$11\r\n", "invalid bulk length"},
        Malformed{"*1\r\n$99999999999999999999\r\n", "invalid bulk length"},
        Malformed{"*1\r\n$2\r\nabcd", "bulk string not terminated by CRLF"},
        Malformed{"*2\r\n$10\r\n0123456789\r\n$6\r\n", "request too large"}));

TEST(RequestParser, AcceptsRequestsExactlyAtTheLimits) {
    ParserLimits limits;
    limits.max_args = 2;
    limits.max_bulk_bytes = 4;
    limits.max_request_bytes = 8;
    RequestParser parser(limits);
    ByteBuffer in;
    Request request;
    in.append("*2\r\n$4\r\nabcd\r\n$4\r\nefgh\r\n");
    EXPECT_EQ(parser.next(in, request), Status::kComplete);
}

}  // namespace
}  // namespace quicksilver
