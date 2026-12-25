#pragma once

#include <string_view>

#include "quicksilver/byte_buffer.h"

namespace quicksilver::resp {

// RESP2 reply serialization. Each function appends one complete reply.

// Simple strings and errors are line-delimited, so CR and LF inside `text` are
// replaced by spaces to keep client-supplied data from forging extra replies.
void write_simple_string(ByteBuffer& out, std::string_view text);
// `message` includes its error code, e.g. "ERR syntax error".
void write_error(ByteBuffer& out, std::string_view message);

void write_integer(ByteBuffer& out, long long value);
void write_bulk_string(ByteBuffer& out, std::string_view bytes);
void write_null(ByteBuffer& out);

}  // namespace quicksilver::resp
