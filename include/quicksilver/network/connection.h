#pragma once

#include <cstddef>

#include "quicksilver/byte_buffer.h"
#include "quicksilver/commands/dispatcher.h"
#include "quicksilver/network/unique_fd.h"
#include "quicksilver/protocol/request_parser.h"

namespace quicksilver {

// One client: a non-blocking socket, its buffers and its parser.
//
// Executing requests and sending their replies are separate steps, so that the
// event loop can make changes durable in between. on_readable() and resume()
// execute requests and only buffer the replies; flush() sends them.
//
// The loop waits for wants_read()/wants_write() and destroys the connection once
// finished(). Every call does a bounded amount of work, so a busy client cannot
// starve the others. Complete requests may remain in the input buffer, for which
// the socket will never report readiness; the loop must call resume() while
// runnable().
class Connection {
public:
    // Default high-water mark. While at least this many reply bytes are unsent, the connection neither
    // executes further commands nor reads. A client that does not read its
    // replies is throttled by TCP instead of growing server memory.
    static constexpr std::size_t kOutputHighWater = 1024 * 1024;

    // Limits per on_readable() or resume(), and per flush().
    static constexpr int kMaxRequestsPerTurn = 256;
    static constexpr std::size_t kMaxWritePerFlush = 1024 * 1024;

    // `socket` must be non-blocking.
    Connection(UniqueFd socket, Dispatcher& dispatcher, ParserLimits limits = {},
               std::size_t output_high_water = kOutputHighWater);

    int fd() const { return socket_.get(); }
    bool wants_read() const;
    bool wants_write() const { return !failed_ && !out_.empty(); }
    bool runnable() const { return !failed_ && backlog_ && out_.size() < output_high_water_; }
    bool finished() const;

    // Reads once and executes requests.
    void on_readable();
    // Executes requests that are already buffered.
    void resume();
    // Sends as many buffered replies as the socket accepts.
    void flush();

    // Stops accepting requests; finished() becomes true once replies are sent.
    void begin_close();

    std::size_t pending_output() const { return out_.size(); }

private:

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
