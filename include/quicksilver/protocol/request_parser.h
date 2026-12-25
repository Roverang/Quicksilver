#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "quicksilver/byte_buffer.h"

namespace quicksilver {

// A command name followed by its arguments. Strings may hold arbitrary bytes.
using Request = std::vector<std::string>;

struct ParserLimits {
    std::size_t max_args = 64 * 1024;
    std::size_t max_bulk_bytes = 16 * 1024 * 1024;
    std::size_t max_request_bytes = 32 * 1024 * 1024;  // Sum of all arguments.
};

// Incremental parser for RESP2 requests (arrays of bulk strings).
//
// State survives between calls, so a request may arrive in any number of
// fragments and completed parts are never rescanned. Inline (plain text)
// commands are deliberately rejected; see docs/design.md.
class RequestParser {
public:
    enum class Status {
        kComplete,    // `out` holds a request; call again for the next one.
        kIncomplete,  // More bytes are needed.
        kError,       // The stream is unusable; see error(). Permanent.
    };

    explicit RequestParser(ParserLimits limits = {}) : limits_(limits) {}

    // Consumes bytes from `in` and tries to produce one request.
    Status next(ByteBuffer& in, Request& out);

    const std::string& error() const { return error_; }

private:
    enum class State { kArrayHeader, kBulkHeader, kBulkBody, kFailed };
    enum class LineStatus { kOk, kIncomplete, kError };

    // Reads "<digits>\r\n" following the one-byte type marker.
    LineStatus read_length(ByteBuffer& in, long long& value, const char* what);
    Status fail(std::string message);

    ParserLimits limits_;
    State state_ = State::kArrayHeader;
    std::size_t args_remaining_ = 0;
    std::size_t bulk_length_ = 0;
    std::size_t request_bytes_ = 0;
    Request args_;
    std::string error_;
};

}  // namespace quicksilver
