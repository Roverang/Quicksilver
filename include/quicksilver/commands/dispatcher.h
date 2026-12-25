#pragma once

#include "quicksilver/byte_buffer.h"
#include "quicksilver/protocol/request_parser.h"
#include "quicksilver/storage/store.h"

namespace quicksilver {

// Maps requests to command handlers. Knows nothing about sockets.
class Dispatcher {
public:
    explicit Dispatcher(Store& store) : store_(store) {}

    // Executes one request and appends exactly one reply to `out`. Arguments may
    // be moved from. Requires a non-empty request.
    void execute(Request& request, ByteBuffer& out);

private:
    Store& store_;
};

}  // namespace quicksilver
