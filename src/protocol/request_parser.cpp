#include "quicksilver/protocol/request_parser.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <utility>

namespace quicksilver {

namespace {

// Type marker + sign + 19 digits + CRLF fits comfortably; anything longer
// cannot be a valid length line.
constexpr std::size_t kMaxHeaderLine = 32;

bool parse_integer(std::string_view text, long long& value) {
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc() && result.ptr == end;
}

std::string describe_byte(char c) {
    const auto byte = static_cast<unsigned char>(c);
    if (std::isprint(byte) != 0) {
        return std::string("'") + c + "'";
    }
    return "byte " + std::to_string(static_cast<unsigned>(byte));
}

}  // namespace

RequestParser::Status RequestParser::fail(std::string message) {
    state_ = State::kFailed;
    error_ = std::move(message);
    args_.clear();
    return Status::kError;
}

RequestParser::LineStatus RequestParser::read_length(ByteBuffer& in, long long& value,
                                                     const char* what) {
    const std::string_view line = in.view().substr(0, kMaxHeaderLine);
    const std::size_t cr = line.find('\r');
    if (cr == std::string_view::npos || cr + 1 == line.size()) {
        if (line.size() < kMaxHeaderLine) {
            return LineStatus::kIncomplete;
        }
        fail(std::string("invalid ") + what + " length");
        return LineStatus::kError;
    }
    if (line[cr + 1] != '\n' || !parse_integer(line.substr(1, cr - 1), value)) {
        fail(std::string("invalid ") + what + " length");
        return LineStatus::kError;
    }
    in.consume(cr + 2);
    return LineStatus::kOk;
}

RequestParser::Status RequestParser::next(ByteBuffer& in, Request& out) {
    for (;;) {
        switch (state_) {
            case State::kFailed:
                return Status::kError;

            case State::kArrayHeader: {
                if (in.empty()) {
                    return Status::kIncomplete;
                }
                if (in.view().front() != '*') {
                    return fail("expected '*', got " + describe_byte(in.view().front()));
                }
                long long count = 0;
                const LineStatus line = read_length(in, count, "multibulk");
                if (line != LineStatus::kOk) {
                    return line == LineStatus::kError ? Status::kError : Status::kIncomplete;
                }
                if (count <= 0) {
                    continue;  // Like Redis, empty and null arrays are ignored.
                }
                if (static_cast<unsigned long long>(count) > limits_.max_args) {
                    return fail("invalid multibulk length");
                }
                // Not reserved up front beyond a small amount: the count is an
                // unverified claim by the client.
                args_.clear();
                args_.reserve(static_cast<std::size_t>(std::min(count, 16LL)));
                args_remaining_ = static_cast<std::size_t>(count);
                request_bytes_ = 0;
                state_ = State::kBulkHeader;
                break;
            }

            case State::kBulkHeader: {
                if (in.empty()) {
                    return Status::kIncomplete;
                }
                if (in.view().front() != '$') {
                    return fail("expected '$', got " + describe_byte(in.view().front()));
                }
                long long length = 0;
                const LineStatus line = read_length(in, length, "bulk");
                if (line != LineStatus::kOk) {
                    return line == LineStatus::kError ? Status::kError : Status::kIncomplete;
                }
                if (length < 0 ||
                    static_cast<unsigned long long>(length) > limits_.max_bulk_bytes) {
                    return fail("invalid bulk length");
                }
                bulk_length_ = static_cast<std::size_t>(length);
                request_bytes_ += bulk_length_;
                if (request_bytes_ > limits_.max_request_bytes) {
                    return fail("request too large");
                }
                state_ = State::kBulkBody;
                break;
            }

            case State::kBulkBody: {
                if (in.size() < bulk_length_ + 2) {
                    return Status::kIncomplete;
                }
                const std::string_view body = in.view();
                if (body[bulk_length_] != '\r' || body[bulk_length_ + 1] != '\n') {
                    return fail("bulk string not terminated by CRLF");
                }
                args_.emplace_back(body.substr(0, bulk_length_));
                in.consume(bulk_length_ + 2);
                if (--args_remaining_ > 0) {
                    state_ = State::kBulkHeader;
                    break;
                }
                state_ = State::kArrayHeader;
                out = std::move(args_);
                args_ = Request();
                return Status::kComplete;
            }
        }
    }
}

}  // namespace quicksilver
