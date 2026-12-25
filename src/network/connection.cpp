#include "quicksilver/network/connection.h"

#include <sys/socket.h>

#include <cerrno>
#include <utility>

#include "quicksilver/protocol/resp_writer.h"

namespace quicksilver {

namespace {
// One read of this size per readiness event keeps a busy client from starving
// the others; level-triggered polling reports any remainder again.
constexpr std::size_t kReadChunk = 64 * 1024;

bool would_block(int error) { return error == EAGAIN || error == EWOULDBLOCK; }
}  // namespace

Connection::Connection(UniqueFd socket, Dispatcher& dispatcher, ParserLimits limits,
                       std::size_t output_high_water)
    : socket_(std::move(socket)),
      dispatcher_(dispatcher),
      parser_(limits),
      output_high_water_(output_high_water) {}

bool Connection::wants_read() const {
    return !failed_ && !peer_eof_ && !closing_ && !backlog_ && out_.size() < output_high_water_;
}

bool Connection::finished() const {
    return failed_ || ((peer_eof_ || closing_) && !backlog_ && out_.empty());
}

void Connection::on_readable() {
    char chunk[kReadChunk];
    ssize_t n = 0;
    do {
        n = ::recv(fd(), chunk, sizeof chunk, 0);
    } while (n < 0 && errno == EINTR);

    if (n > 0) {
        in_.append(std::string_view(chunk, static_cast<std::size_t>(n)));
    } else if (n == 0) {
        peer_eof_ = true;
    } else {
        failed_ = !would_block(errno);
        return;
    }
    advance();
}

void Connection::on_writable() { advance(); }

void Connection::resume() { advance(); }

void Connection::begin_close() {
    closing_ = true;
    backlog_ = false;
    in_.clear();
}

void Connection::advance() {
    execute_buffered();
    flush();
}

void Connection::execute_buffered() {
    backlog_ = false;
    Request request;
    for (int executed = 0; !closing_; ++executed) {
        if (executed == kMaxRequestsPerTurn || out_.size() >= output_high_water_) {
            backlog_ = true;
            return;
        }
        switch (parser_.next(in_, request)) {
            case RequestParser::Status::kComplete:
                dispatcher_.execute(request, out_);
                break;
            case RequestParser::Status::kIncomplete:
                return;
            case RequestParser::Status::kError:
                // Framing is lost, so nothing after this point can be trusted.
                resp::write_error(out_, "ERR Protocol error: " + parser_.error());
                begin_close();
                return;
        }
    }
}

void Connection::flush() {
    std::size_t budget = kMaxWritePerTurn;
    while (!out_.empty() && budget > 0) {
        const std::string_view pending = out_.view().substr(0, budget);
        const ssize_t n = ::send(fd(), pending.data(), pending.size(), MSG_NOSIGNAL);
        if (n >= 0) {
            out_.consume(static_cast<std::size_t>(n));
            budget -= static_cast<std::size_t>(n);
        } else if (errno != EINTR) {
            failed_ = !would_block(errno);
            return;
        }
    }
}

}  // namespace quicksilver
