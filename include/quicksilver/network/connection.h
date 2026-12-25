#pragma once

#include <cstddef>

#include "quicksilver/byte_buffer.h"
#include "quicksilver/commands/dispatcher.h"
#include "quicksilver/network/unique_fd.h"
#include "quicksilver/protocol/request_parser.h"

namespace quicksilver {

// One client: a non-blocking socket, its buffers and its parser.
//
// The event loop polls for wants_read()/wants_write(), calls the matching
// handler, and destroys the connection once finished(). The class is independent
// of the readiness API, so moving from poll to epoll does not affect it.
class Connection {
public:
    // Default high-water mark. While at least this many reply bytes are unsent, the connection neither
    // executes further commands nor reads. A client that does not read its
    // replies is throttled by TCP instead of growing server memory.
    static constexpr std::size_t kOutputHighWater = 1024 * 1024;

    // `socket` must be non-blocking.
    Connection(UniqueFd socket, Dispatcher& dispatcher, ParserLimits limits = {},
               std::size_t output_high_water = kOutputHighWater);

    int fd() const { return socket_.get(); }
    bool wants_read() const;
    bool wants_write() const { return !failed_ && !out_.empty(); }
    bool finished() const;

    void on_readable();
    void on_writable();

    // Stops accepting requests; finished() becomes true once replies are sent.
    void begin_close();

    std::size_t pending_output() const { return out_.size(); }

private:
    void advance();
    void execute_buffered();
    void flush();

    UniqueFd socket_;
    Dispatcher& dispatcher_;
    RequestParser parser_;
    std::size_t output_high_water_;
    ByteBuffer in_;
    ByteBuffer out_;
    bool failed_ = false;    // Socket error: abandon immediately.
    bool peer_eof_ = false;  // Peer sent FIN; it may still read replies.
    bool closing_ = false;   // Execute nothing more; flush, then close.
    bool stalled_ = false;   // Input may hold requests held back by high water.
};

}  // namespace quicksilver
