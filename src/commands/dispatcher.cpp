#include "quicksilver/commands/dispatcher.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "quicksilver/protocol/resp_writer.h"

namespace quicksilver {

namespace {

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

void set(Store& store, Request& args, ByteBuffer& out) {
    if (args.size() > 3) {  // Options such as EX arrive in Phase 4.
        resp::write_error(out, "ERR syntax error");
        return;
    }
    store.set(std::move(args[1]), std::move(args[2]));
    resp::write_simple_string(out, "OK");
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
};

char to_lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }

bool matches(std::string_view input, std::string_view lowercase_name) {
    return input.size() == lowercase_name.size() &&
           std::equal(input.begin(), input.end(), lowercase_name.begin(),
                      [](char a, char b) { return to_lower(a) == b; });
}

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
