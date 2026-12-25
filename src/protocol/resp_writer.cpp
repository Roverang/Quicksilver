#include "quicksilver/protocol/resp_writer.h"

#include <string>

namespace quicksilver::resp {

namespace {

void write_line(ByteBuffer& out, char marker, std::string_view text) {
    out.append(marker);
    for (const char c : text) {
        out.append(c == '\r' || c == '\n' ? ' ' : c);
    }
    out.append("\r\n");
}

}  // namespace

void write_simple_string(ByteBuffer& out, std::string_view text) { write_line(out, '+', text); }

void write_error(ByteBuffer& out, std::string_view message) { write_line(out, '-', message); }

void write_integer(ByteBuffer& out, long long value) {
    write_line(out, ':', std::to_string(value));
}

void write_bulk_string(ByteBuffer& out, std::string_view bytes) {
    write_line(out, '$', std::to_string(bytes.size()));
    out.append(bytes);
    out.append("\r\n");
}

void write_null(ByteBuffer& out) { out.append("$-1\r\n"); }

}  // namespace quicksilver::resp
