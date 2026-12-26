#include <sys/resource.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "quicksilver/ascii.h"
#include "quicksilver/commands/dispatcher.h"
#include "quicksilver/network/server.h"
#include "quicksilver/parse_integer.h"
#include "quicksilver/storage/store.h"

namespace {

constexpr char kUsage[] =
    "Usage: quicksilver [options]\n"
    "  --host ADDR        Address to bind (default 127.0.0.1)\n"
    "  --port PORT        TCP port; 0 picks a free one (default 6379)\n"
    "  --max-clients N    Simultaneous client limit (default 1000)\n"
    "  --max-memory SIZE  Limit for keys and values, e.g. 512kb, 100mb or 2gb\n"
    "                     (default 0: unlimited). Least recently used keys are\n"
    "                     evicted. Process memory use will be higher.\n"
    "  --help             Show this message\n";

struct Options {
    quicksilver::ServerConfig server;
    std::size_t max_memory = 0;
};

quicksilver::Server* g_server = nullptr;

extern "C" void handle_stop_signal(int) { g_server->request_stop(); }

unsigned long parse_number(std::string_view option, std::string_view text, unsigned long min,
                           unsigned long max) {
    unsigned long value = 0;
    if (!quicksilver::parse_integer(text, value) || value < min || value > max) {
        throw std::invalid_argument("invalid value for " + std::string(option) + ": '" +
                                    std::string(text) + "'");
    }
    return value;
}

// Parses a byte count with an optional kb, mb or gb suffix (powers of 1024).
std::size_t parse_size(std::string_view option, std::string_view text) {
    std::string_view digits = text;
    unsigned shift = 0;
    if (text.size() > 2) {
        const std::string_view suffix = text.substr(text.size() - 2);
        for (const auto& [name, bits] : {std::pair("kb", 10u), {"mb", 20u}, {"gb", 30u}}) {
            if (quicksilver::equals_ignoring_case(suffix, name)) {
                shift = bits;
                digits.remove_suffix(2);
            }
        }
    }
    std::size_t value = 0;
    if (!quicksilver::parse_integer(digits, value) ||
        value > std::numeric_limits<std::size_t>::max() >> shift) {
        throw std::invalid_argument("invalid value for " + std::string(option) + ": '" +
                                    std::string(text) + "'");
    }
    return value << shift;
}

// Returns false if --help was requested.
bool parse_arguments(int argc, char** argv, Options& options) {
    quicksilver::ServerConfig& config = options.server;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option = argv[i];
        if (option == "--help") {
            return false;
        }
        if (option != "--host" && option != "--port" && option != "--max-clients" &&
            option != "--max-memory") {
            throw std::invalid_argument("unknown option: " + std::string(option));
        }
        if (++i == argc) {
            throw std::invalid_argument("missing value for " + std::string(option));
        }
        if (option == "--host") {
            config.host = argv[i];
        } else if (option == "--port") {
            config.port = static_cast<std::uint16_t>(parse_number(option, argv[i], 0, 65535));
        } else if (option == "--max-memory") {
            options.max_memory = parse_size(option, argv[i]);
        } else {
            config.max_clients = parse_number(option, argv[i], 1, 1000000);
        }
    }
    return true;
}

// Each client needs a descriptor, and the default soft limit is often 1024.
void raise_descriptor_limit(std::size_t max_clients) {
    constexpr rlim_t kReserved = 32;  // Listener, epoll, standard streams, etc.
    const rlim_t needed = max_clients + kReserved;
    rlimit limit{};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur >= needed) {
        return;
    }
    limit.rlim_cur = std::min(needed, limit.rlim_max);
    if (setrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur < needed) {
        std::fprintf(stderr, "warning: descriptor limit is too low for %zu clients\n",
                     max_clients);
    }
}

bool is_loopback(std::string_view host) {
    return host == "localhost" || host == "::1" || host.substr(0, 4) == "127.";
}

void install_signal_handlers(quicksilver::Server& server) {
    g_server = &server;
    struct sigaction action {};
    action.sa_handler = handle_stop_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    const quicksilver::ServerConfig& config = options.server;
    try {
        if (!parse_arguments(argc, argv, options)) {
            std::fputs(kUsage, stdout);
            return 0;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "quicksilver: %s\n%s", e.what(), kUsage);
        return 2;
    }

    try {
        raise_descriptor_limit(config.max_clients);
        quicksilver::Store store(options.max_memory);
        quicksilver::Dispatcher dispatcher(store);
        // Static so the signal handlers can never observe a destroyed server.
        static quicksilver::Server server(config, dispatcher, store);
        install_signal_handlers(server);
        if (!is_loopback(config.host)) {
            std::fprintf(stderr,
                         "warning: listening on a non-loopback address without "
                         "authentication or encryption\n");
        }
        std::printf("quicksilver listening on %s:%u\n", config.host.c_str(),
                    static_cast<unsigned>(server.port()));
        std::fflush(stdout);
        server.run();
        std::puts("quicksilver stopped");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "quicksilver: %s\n", e.what());
        return 1;
    }
}
