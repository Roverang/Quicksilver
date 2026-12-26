#include "quicksilver/commands/dispatcher.h"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "quicksilver/parse_integer.h"
#include "quicksilver/protocol/resp_writer.h"

namespace quicksilver {

namespace {

char to_lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool matches(std::string_view input, std::string_view lowercase_name) {
    return input.size() == lowercase_name.size() &&
           std::equal(input.begin(), input.end(), lowercase_name.begin(),
                      [](char a, char b) { return to_lower(a) == b; });
}

void write_invalid_expire_time(ByteBuffer& out, std::string_view command) {
    resp::write_error(out, "ERR invalid expire time in '" + std::string(command) + "' command");
}

// Parses a duration given in units of `unit_ms`. On failure, writes an error reply
// and returns false. The result may be negative but its magnitude is at most
// Store::kMaxTtlMs.
bool parse_ttl(std::string_view text, std::int64_t unit_ms, std::string_view command,
               ByteBuffer& out, std::int64_t& ttl_ms) {
    std::int64_t amount = 0;
    if (!parse_integer(text, amount)) {
        resp::write_error(out, "ERR value is not an integer or out of range");
        return false;
    }
    const std::int64_t limit = Store::kMaxTtlMs / unit_ms;
    if (amount > limit || amount < -limit) {
        write_invalid_expire_time(out, command);
        return false;
    }
    ttl_ms = amount * unit_ms;
    return true;
}

void ping(Store&, Request& args, ByteBuffer& out) {
    if (args.size() == 2) {
        resp::write_bulk_string(out, args[1]);
    } else {
        resp::write_simple_string(out, "PONG");
    }
}

void echo(Store&, Request& args, ByteBuffer& out) { resp::write_bulk_string(out, args[1]); }

void get(Store& store, Request& args, ByteBuffer& out) {
    if (const std::string* value = store.get(args[1])) {
        resp::write_bulk_string(out, *value);
    } else {
        resp::write_null(out);
    }
}

void write_set_result(ByteBuffer& out, bool stored) {
    if (stored) {
        resp::write_simple_string(out, "OK");
    } else {
        resp::write_error(out, "OOM key and value exceed the configured memory limit");
    }
}

void set(Store& store, Request& args, ByteBuffer& out) {
    // SET key value [EX seconds | PX milliseconds]
    if (args.size() == 3) {
        write_set_result(out, store.set(std::move(args[1]), std::move(args[2])));
        return;
    }
    const bool seconds = matches(args[3], "ex");
    if (args.size() != 5 || !(seconds || matches(args[3], "px"))) {
        resp::write_error(out, "ERR syntax error");
        return;
    }
    std::int64_t ttl_ms = 0;
    if (!parse_ttl(args[4], seconds ? 1000 : 1, "set", out, ttl_ms)) {
        return;
    }
    if (ttl_ms <= 0) {  // Unlike EXPIRE, where this means "delete now".
        write_invalid_expire_time(out, "set");
        return;
    }
    write_set_result(out, store.set(std::move(args[1]), std::move(args[2]), ttl_ms));
}

void expire(Store& store, Request& args, ByteBuffer& out) {
    std::int64_t ttl_ms = 0;
    if (parse_ttl(args[2], 1000, "expire", out, ttl_ms)) {
        resp::write_integer(out, store.expire(args[1], ttl_ms) ? 1 : 0);
    }
}

void ttl(Store& store, Request& args, ByteBuffer& out) {
    const std::int64_t ms = store.ttl_ms(args[1]);
    // -1 and -2 are part of the protocol. Real durations round to the nearest
    // second, as in Redis.
    resp::write_integer(out, ms < 0 ? ms : (ms + 500) / 1000);
}

void del(Store& store, Request& args, ByteBuffer& out) {
    long long removed = 0;
    for (std::size_t i = 1; i < args.size(); ++i) {
        removed += store.erase(args[i]) ? 1 : 0;
    }
    resp::write_integer(out, removed);
}

constexpr std::size_t kUnlimited = std::numeric_limits<std::size_t>::max();

struct Command {
    std::string_view name;  // Lowercase.
    std::size_t min_args;   // Counts include the command name.
    std::size_t max_args;
    void (*handler)(Store&, Request&, ByteBuffer&);
};

constexpr Command kCommands[] = {
    {"get", 2, 2, get},
    {"set", 3, kUnlimited, set},
    {"del", 2, kUnlimited, del},
    {"ping", 1, 2, ping},
    {"echo", 2, 2, echo},
    {"expire", 3, 3, expire},
    {"ttl", 2, 2, ttl},
};

}  // namespace

void Dispatcher::execute(Request& request, ByteBuffer& out) {
    assert(!request.empty());
    const auto* command =
        std::find_if(std::begin(kCommands), std::end(kCommands),
                     [&](const Command& c) { return matches(request[0], c.name); });
    if (command == std::end(kCommands)) {
        // Truncated: the name is untrusted and may be megabytes long.
        resp::write_error(out, "ERR unknown command '" + request[0].substr(0, 128) + "'");
        return;
    }
    if (request.size() < command->min_args || request.size() > command->max_args) {
        resp::write_error(out, "ERR wrong number of arguments for '" +
                                   std::string(command->name) + "' command");
        return;
    }
    command->handler(store_, request, out);
}

}  // namespace quicksilver
