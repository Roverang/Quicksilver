// Load generator for servers that speak RESP2. Deliberately shares no code with
// Quicksilver, so that it treats Quicksilver and Redis alike.
//
// Closed loop: every connection sends a batch of `pipeline` requests, waits for all
// replies and sends the next batch. The latency of a request is the time from the
// start of sending its batch until its reply has been received. A stalled server
// therefore also stalls the generator, which then sends fewer requests during the
// stall than independent users would; high percentiles look better than they would
// under a fixed arrival rate ("coordinated omission").
//
// Prints one JSON object.

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct Options {
    int port = 0;
    int clients = 50;
    int threads = 4;
    long requests = 100000;
    int pipeline = 1;
    int value_size = 100;
    int get_percent = 0;
    long keys = 100000;
    long first_key = 0;       // With sequential.
    bool sequential = false;  // Each key once, in order, instead of random keys.
    int idle = 0;             // Additional connections that never send anything.
    long seed = 1;
};

[[noreturn]] void die(const char* what) {
    std::perror(what);
    std::exit(1);
}

int connect_to(int port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
        die("connect");
    }
    const int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

// Finds the end of replies in a byte stream: simple strings, errors, integers and
// bulk strings.
class ReplyScanner {
public:
    long errors = 0;
    long misses = 0;

    // Returns the number of replies completed by these bytes.
    int feed(const char* data, std::size_t size) {
        int completed = 0;
        std::size_t i = 0;
        while (i < size) {
            if (body_left_ > 0) {
                const std::size_t n = std::min(body_left_, size - i);
                body_left_ -= n;
                i += n;
                completed += body_left_ == 0;
                continue;
            }
            const char c = data[i++];
            if (c != '\n') {
                line_ += c;
                continue;
            }
            completed += end_line();
            line_.clear();
        }
        return completed;
    }

private:
    int end_line() {
        if (line_[0] == '$') {
            const long length = std::atol(line_.c_str() + 1);
            if (length >= 0) {
                body_left_ = static_cast<std::size_t>(length) + 2;
                return 0;
            }
            ++misses;
        } else if (line_[0] == '-') {
            if (errors++ == 0) {
                std::fprintf(stderr, "error reply: %s\n", line_.c_str());
            }
        }
        return 1;
    }

    std::string line_;
    std::size_t body_left_ = 0;
};

struct Connection {
    int fd = -1;
    std::string out;
    std::size_t sent = 0;
    int outstanding = 0;
    bool wants_write = false;
    Clock::time_point batch_start;
    ReplyScanner scanner;
};

class Worker {
public:
    Worker(const Options& options, int index, pthread_barrier_t& barrier)
        : options_(options),
          barrier_(barrier),
          remaining_(share(options.requests, index)),
          random_(static_cast<std::uint64_t>(options.seed) * 1000003 +
                  static_cast<std::uint64_t>(index)),
          value_(static_cast<std::size_t>(options.value_size), 'x') {
        next_key_ = options.first_key;
        for (int i = 0; i < index; ++i) {
            next_key_ += share(options.requests, i);
        }
        connections_.resize(static_cast<std::size_t>(share(options.clients, index)));
        latencies_ns.reserve(static_cast<std::size_t>(remaining_));
    }

    void run() {
        const int epoll = ::epoll_create1(0);
        for (Connection& c : connections_) {
            c.fd = connect_to(options_.port);
            epoll_event event{};
            event.events = EPOLLIN;
            event.data.ptr = &c;
            ::epoll_ctl(epoll, EPOLL_CTL_ADD, c.fd, &event);
        }
        ::pthread_barrier_wait(&barrier_);
        start = Clock::now();
        for (Connection& c : connections_) {
            start_batch(epoll, c);
        }
        std::vector<epoll_event> events(512);
        std::vector<char> buffer(256 * 1024);
        while (outstanding_ > 0) {
            const int n = ::epoll_wait(epoll, events.data(), static_cast<int>(events.size()), 60000);
            if (n == 0) {
                std::fprintf(stderr, "no reply for 60 seconds\n");
                std::exit(1);
            }
            for (int i = 0; i < n; ++i) {
                auto& c = *static_cast<Connection*>(events[static_cast<std::size_t>(i)].data.ptr);
                if (events[static_cast<std::size_t>(i)].events & EPOLLOUT) {
                    send_some(epoll, c);
                }
                if (events[static_cast<std::size_t>(i)].events & ~EPOLLOUT) {
                    receive_some(epoll, c, buffer);
                }
            }
        }
        end = Clock::now();
        rusage usage{};
        ::getrusage(RUSAGE_THREAD, &usage);
        cpu_seconds = static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) +
                      static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
        for (Connection& c : connections_) {
            errors += c.scanner.errors;
            misses += c.scanner.misses;
            ::close(c.fd);
        }
        ::close(epoll);
    }

    std::vector<std::uint64_t> latencies_ns;
    Clock::time_point start, end;
    double cpu_seconds = 0;
    long errors = 0;
    long misses = 0;

private:
    long share(long total, int index) const {
        return total / options_.threads + (index < total % options_.threads ? 1 : 0);
    }

    std::uint64_t random() {  // splitmix64
        std::uint64_t z = random_ += 0x9e3779b97f4a7c15;
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9;
        z = (z ^ (z >> 27)) * 0x94d049bb133111eb;
        return z ^ (z >> 31);
    }

    void start_batch(int epoll, Connection& c) {
        const int count = static_cast<int>(std::min<long>(remaining_, options_.pipeline));
        if (count == 0) {
            return;
        }
        remaining_ -= count;
        outstanding_ += count;
        c.outstanding = count;
        c.out.clear();
        c.sent = 0;
        for (int i = 0; i < count; ++i) {
            const long number =
                options_.sequential
                    ? next_key_++
                    : static_cast<long>(random() % static_cast<std::uint64_t>(options_.keys));
            char key[32];
            std::snprintf(key, sizeof key, "key:%012ld", number);  // Always 16 bytes.
            if (static_cast<int>(random() % 100) < options_.get_percent) {
                c.out.append("*2\r\n$3\r\nGET\r\n$16\r\n").append(key).append("\r\n");
            } else {
                c.out.append("*3\r\n$3\r\nSET\r\n$16\r\n").append(key).append("\r\n$");
                c.out.append(std::to_string(value_.size())).append("\r\n");
                c.out.append(value_).append("\r\n");
            }
        }
        c.batch_start = Clock::now();
        send_some(epoll, c);
    }

    void send_some(int epoll, Connection& c) {
        while (c.sent < c.out.size()) {
            const ssize_t n = ::send(c.fd, c.out.data() + c.sent, c.out.size() - c.sent,
                                     MSG_DONTWAIT | MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EAGAIN) {
                    break;
                }
                die("send");
            }
            c.sent += static_cast<std::size_t>(n);
        }
        const bool wants_write = c.sent < c.out.size();
        if (wants_write != c.wants_write) {
            c.wants_write = wants_write;
            epoll_event event{};
            event.events = EPOLLIN | (wants_write ? static_cast<unsigned>(EPOLLOUT) : 0u);
            event.data.ptr = &c;
            ::epoll_ctl(epoll, EPOLL_CTL_MOD, c.fd, &event);
        }
    }

    void receive_some(int epoll, Connection& c, std::vector<char>& buffer) {
        const ssize_t n = ::recv(c.fd, buffer.data(), buffer.size(), MSG_DONTWAIT);
        if (n < 0 && errno == EAGAIN) {
            return;
        }
        if (n <= 0) {
            die("connection lost");
        }
        const int completed = c.scanner.feed(buffer.data(), static_cast<std::size_t>(n));
        const auto latency = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - c.batch_start)
                .count());
        latencies_ns.insert(latencies_ns.end(), static_cast<std::size_t>(completed), latency);
        c.outstanding -= completed;
        outstanding_ -= completed;
        if (c.outstanding < 0) {
            std::fprintf(stderr, "more replies than requests\n");
            std::exit(1);
        }
        if (c.outstanding == 0) {
            start_batch(epoll, c);
        }
    }

    const Options& options_;
    pthread_barrier_t& barrier_;
    long remaining_;
    long next_key_ = 0;
    long outstanding_ = 0;
    std::uint64_t random_;
    std::string value_;
    std::vector<Connection> connections_;
};

Options parse(int argc, char** argv) {
    Options o;
    std::map<std::string, long> values;
    if (argc % 2 == 0) {
        std::fprintf(stderr, "usage: loadgen --port N [--option N]...; see struct Options\n");
        std::exit(2);
    }
    for (int i = 1; i + 1 < argc; i += 2) {
        values[argv[i]] = std::atol(argv[i + 1]);
    }
    const auto take = [&](const char* name, auto& target) {
        const auto it = values.find(name);
        if (it != values.end()) {
            target = static_cast<std::remove_reference_t<decltype(target)>>(it->second);
            values.erase(it);
        }
    };
    take("--port", o.port);
    take("--clients", o.clients);
    take("--threads", o.threads);
    take("--requests", o.requests);
    take("--pipeline", o.pipeline);
    take("--value-size", o.value_size);
    take("--get-percent", o.get_percent);
    take("--keys", o.keys);
    take("--first-key", o.first_key);
    take("--sequential", o.sequential);
    take("--idle", o.idle);
    take("--seed", o.seed);
    if (!values.empty() || o.port <= 0 || o.clients < 1 || o.threads < 1 || o.pipeline < 1 ||
        o.keys < 1 || o.requests < 1 || o.value_size < 0) {
        std::fprintf(stderr, "invalid option%s%s\n", values.empty() ? " value" : ": ",
                     values.empty() ? "" : values.begin()->first.c_str());
        std::exit(2);
    }
    o.threads = std::min(o.threads, o.clients);
    return o;
}

}  // namespace

int main(int argc, char** argv) {
    const Options options = parse(argc, argv);
    std::vector<int> idle;
    for (int i = 0; i < options.idle; ++i) {
        idle.push_back(connect_to(options.port));
    }
    pthread_barrier_t barrier;
    ::pthread_barrier_init(&barrier, nullptr, static_cast<unsigned>(options.threads));
    std::vector<Worker> workers;
    workers.reserve(static_cast<std::size_t>(options.threads));
    std::vector<std::thread> threads;
    for (int i = 0; i < options.threads; ++i) {
        workers.emplace_back(options, i, barrier);
    }
    for (Worker& w : workers) {
        threads.emplace_back([&w] { w.run(); });
    }
    for (std::thread& t : threads) {
        t.join();
    }

    std::vector<std::uint64_t> all;
    auto start = Clock::time_point::max();
    auto end = Clock::time_point::min();
    double busiest = 0;
    long errors = 0, misses = 0;
    for (Worker& w : workers) {
        all.insert(all.end(), w.latencies_ns.begin(), w.latencies_ns.end());
        start = std::min(start, w.start);
        end = std::max(end, w.end);
        busiest = std::max(busiest, w.cpu_seconds);
        errors += w.errors;
        misses += w.misses;
    }
    std::sort(all.begin(), all.end());
    // Nearest-rank percentile.
    const auto percentile_us = [&all](double p) {
        const double rank = std::ceil(p / 100 * static_cast<double>(all.size()));
        return static_cast<double>(all[static_cast<std::size_t>(std::max(rank, 1.0)) - 1]) / 1000;
    };
    double sum = 0;
    for (const std::uint64_t ns : all) {
        sum += static_cast<double>(ns);
    }
    const double seconds = std::chrono::duration<double>(end - start).count();
    std::printf(
        "{\"requests\": %zu, \"seconds\": %.6f, \"rps\": %.1f, \"mean_us\": %.1f, "
        "\"p50_us\": %.1f, \"p95_us\": %.1f, \"p99_us\": %.1f, \"p999_us\": %.1f, "
        "\"max_us\": %.1f, \"errors\": %ld, \"misses\": %ld, \"busiest_thread\": %.3f}\n",
        all.size(), seconds, static_cast<double>(all.size()) / seconds,
        sum / static_cast<double>(all.size()) / 1000, percentile_us(50), percentile_us(95),
        percentile_us(99), percentile_us(99.9), percentile_us(100), errors, misses,
        busiest / seconds);
    return 0;
}
