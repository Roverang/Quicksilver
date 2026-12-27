# Quicksilver

An in-memory key-value server in C++17 for Linux that speaks a small subset of
the Redis protocol (RESP2). It is an independent implementation built to study
networking, storage and reliability. It is **not** a replacement for Redis.

**Status: phases 1 to 6 of 8 are complete** (tags `p01` to `p06`). Phase 7,
benchmarking, is in progress: its tools are in `benchmarks/`, but no performance
results have been published yet.

## Features

- **Event-driven networking.** One thread, level-triggered `epoll`, with bounded work
  per client and turn, and backpressure for clients that do not read their replies.
- **RESP2 protocol.** An incremental parser with size limits. Works with `redis-cli`.
- **Custom hash table.** Separate chaining, incremental rehashing and seeded
  SipHash-2-4, so growing never blocks clients for a full rehash.
- **Key expiration.** Expired keys are never visible. An indexed min-heap reclaims
  them in deadline order.
- **Memory limit.** Exact accounting of the dataset and exact LRU eviction.
- **Crash-safe persistence.** A checksummed write-ahead log with group commit, three
  sync policies and recovery that refuses to skip corruption silently.

## Architecture

```
 clients
    │ RESP2 over TCP
    ▼
 Server ── event loop on Epoll, clients in ClientTable
    │
    ▼
 Connection ─► RequestParser ─► Dispatcher ─► Store ─► HashTable
    ▲                                           │      ExpirationHeap
    │                                           │      LruList
    │                                           ▼
    └── replies, sent after the commit ◄────── Wal ─► log file
```

Each iteration of the event loop executes the requests of all ready clients, writes
and syncs the log once for all of them, and only then sends the replies. Under the
default sync policy, an acknowledged write is therefore already on disk.

| Path | Contents |
|---|---|
| `include/quicksilver/`, `src/` | The server: `network`, `protocol`, `commands`, `storage`, `persistence` |
| `tests/unit/` | GoogleTest unit tests |
| `tests/integration/` | Python tests against the real server, and the crash harness |
| `benchmarks/` | Load generator and benchmark runner (in progress) |
| `docs/` | Design documents |

| Document | Topic |
|---|---|
| [design.md](docs/design.md) | Event loop, protocol, limits and known limitations |
| [storage.md](docs/storage.md) | Hash table and incremental rehashing |
| [expiration.md](docs/expiration.md) | Key expiration |
| [memory.md](docs/memory.md) | Memory accounting and LRU eviction |
| [persistence.md](docs/persistence.md) | Guarantees, recovery and log format |

## Build and test

Requires Linux (or WSL), CMake 3.21+, Ninja, a C++17 compiler and Python 3.
GoogleTest 1.17.0 is downloaded into the build tree if it is not installed.

```sh
git clone https://github.com/Roverang/Quicksilver.git
cd Quicksilver
scripts/check.sh            # build and test with sanitizers, then in release mode
scripts/check.sh release    # one preset: debug, release or asan
```

Build output goes to `~/build/quicksilver/<preset>`, outside the source tree, so
that sources can live on a Windows drive without slowing down compilation.

The `redis-cli` tests are skipped unless it is on `PATH` or named by `REDIS_CLI`.

To build without running the tests:

```sh
cmake --preset release
cmake --build --preset release
```

### Test results

Last verified on 2026-12-27 from a clean export of the committed sources, on Ubuntu
26.04 under WSL2 with GCC 15.2:

| Check | Result |
|---|---|
| Release build | 163 of 163 tests passed |
| Debug build with AddressSanitizer and UndefinedBehaviorSanitizer | 163 of 163 tests passed |
| Compiler warnings | None |
| Crash harness, 120 campaigns of 5 cycles, seeds 1 and 2 | 600 crashes, 0 failed campaigns |

The 163 tests are 149 unit tests and 14 integration suites, including the `redis-cli`
tests. The crash harness kills the server and simulates power failures by cutting the
unsynced end of the log, and checks each recovery against the guarantees of the sync
policy in use: `always` may lose no acknowledged operation, while `everysec` and
`never` may lose recent ones in a power failure. Real power failures have not been
tested; see
[docs/persistence.md](docs/persistence.md#testing).

## Run

```sh
~/build/quicksilver/release/quicksilver --port 6379
```

| Option | Default | Meaning |
|---|---|---|
| `--host ADDR` | `127.0.0.1` | Address to bind |
| `--port PORT` | `6379` | TCP port; `0` picks a free one |
| `--max-clients N` | `1000` | Simultaneous connection limit |
| `--max-memory SIZE` | `0` (unlimited) | Limit for keys and values, e.g. `100mb`. Least recently used keys are evicted. Process memory use is higher |
| `--wal FILE` | off | Write-ahead log, replayed on startup. Without it, data is lost on exit |
| `--wal-sync POLICY` | `always` | `always` syncs to disk before acknowledging, `everysec` about once a second, `never` leaves it to the kernel |
| `--wal-repair` | off | If the log is corrupted, keep the part before the damage and set the rest aside |

[docs/persistence.md](docs/persistence.md) states which failures each policy
survives, and which it does not.

There is no authentication or encryption. Keep it on loopback.
`SIGINT` or `SIGTERM` shuts it down gracefully.

### Examples

Basic commands and expiration:

```console
$ redis-cli SET greeting "hello world"
OK
$ redis-cli GET greeting
"hello world"
$ redis-cli SET session abc123 EX 60
OK
$ redis-cli TTL session
(integer) 60
$ redis-cli DEL greeting missing
(integer) 1
```

A server with a memory limit and persistence:

```sh
~/build/quicksilver/release/quicksilver --max-memory 100mb --wal data.wal
```

Data survives even `kill -9`:

```console
$ redis-cli SET durable yes
OK
$ pkill -9 -x quicksilver
$ ~/build/quicksilver/release/quicksilver --wal data.wal &
$ redis-cli GET durable
"yes"
```

## Commands

| Command | Reply |
|---|---|
| `PING [message]` | `PONG`, or the message |
| `ECHO message` | The message |
| `SET key value [EX seconds \| PX milliseconds]` | `OK`. Without an option, clears any expiration |
| `GET key` | The value, or null |
| `DEL key [key ...]` | Number of keys removed |
| `EXPIRE key seconds` | 1, or 0 if the key does not exist. Zero or less deletes the key |
| `INFO [section]` | Statistics. Sections: `memory`, `stats`, `keyspace` |
| `TTL key` | Seconds left, -1 without expiration, -2 if the key does not exist |

Keys and values are binary-safe.

## Limitations

- The log is never compacted, so it and the recovery time grow with every write.
- One thread executes all commands, so throughput does not scale with cores.
- No replication, clustering, transactions, authentication or encryption.
- `--max-memory` limits the dataset, not the memory of the whole process.

Each design document lists the limitations of its part.

## License

[MIT](LICENSE). No code is copied from Redis or from the educational references
([build-your-own.org](https://build-your-own.org/redis/),
[CodeCrafters](https://github.com/codecrafters-io/build-your-own-redis)).
