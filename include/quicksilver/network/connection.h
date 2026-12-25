#pragma once

#include <cstddef>

#include "quicksilver/byte_buffer.h"
#include "quicksilver/commands/dispatcher.h"
#include "quicksilver/network/unique_fd.h"
#include "quicksilver/protocol/request_parser.h"

namespace quicksilver {

// One client: a non-blocking socket, its buffers and its parser.
//
// The event loop waits for wants_read()/wants_write(), calls the matching
// handler, and destroys the connection once finished(). Each handler call is one
// "turn" with bounded work, so a busy client cannot starve the others. A turn may
// leave complete requests in the input buffer, for which the socket will never
// report readiness; the loop must call resume() while runnable().
class Connection {
public:
    // Default high-water mark. While at least this many reply bytes are unsent, the connection neither
    // executes further commands nor reads. A client that does not read its
    // replies is throttled by TCP instead of growing server memory.
    static constexpr std::size_t kOutputHighWater = 1024 * 1024;

    // Limits per turn, in addition to one bounded read.
    static constexpr int kMaxRequestsPerTurn = 256;
    static constexpr std::size_t kMaxWritePerTurn = 1024 * 1024;

    // `socket` must be non-blocking.
    Connection(UniqueFd socket, Dispatcher& dispatcher, ParserLimits limits = {},
               std::size_t output_high_water = kOutputHighWater);

    int fd() const { return socket_.get(); }
    bool wants_read() const;
    bool wants_write() const { return !failed_ && !out_.empty(); }
    bool runnable() const { return !failed_ && backlog_ && out_.size() < output_high_water_; }
    bool finished() const;

    void on_readable();
    void on_writable();
    void resume();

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
    bool backlog_ = false;   // Input may hold requests that a turn left behind.
};

}  // namespace quicksilver
