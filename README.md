# Quicksilver

[![CI](https://github.com/Roverang/Quicksilver/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/Roverang/Quicksilver/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

An in-memory key-value server in C++17 for Linux that speaks a small subset of
the Redis protocol (RESP2). It is an independent implementation built to study
networking, storage and reliability. It is **not** a replacement for Redis.

**Status: phases 1 to 6 of 8 are complete** (tags `p01` to `p06`). Phase 7,
benchmarking, is paused: its tools are in `benchmarks/`, but no performance results
have been published yet.

[Version 0.9.0](https://github.com/Roverang/Quicksilver/releases/tag/v0.9.0) is a
pre-release with a ready-made binary for x86-64 Linux and installation instructions.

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

```mermaid
flowchart TB
    clients([Clients]) <-->|RESP2 over TCP| Connection

    subgraph network [Network: one thread]
        Server[Server<br/>event loop on epoll] --> ClientTable
        ClientTable --> Connection[Connection<br/>buffers, backpressure]
    end

    Connection --> RequestParser --> Dispatcher
    Dispatcher --> Store

    subgraph storage [Storage]
        Store --> HashTable[HashTable<br/>incremental rehashing]
        Store --> ExpirationHeap[ExpirationHeap<br/>deadlines]
        Store --> LruList[LruList<br/>eviction order]
    end

    Store -->|every change| Wal[Wal<br/>write-ahead log]
    Server -->|commit before replies| Wal
    Wal <-->|append, sync, replay| file[(Log file)]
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
| `tests/docker/` | Check of the container image and Compose configurations |
| `docs/` | Design documents |

| Document | Topic |
|---|---|
| [design.md](docs/design.md) | Event loop, protocol, limits and known limitations |
| [storage.md](docs/storage.md) | Hash table and incremental rehashing |
| [expiration.md](docs/expiration.md) | Key expiration |
| [memory.md](docs/memory.md) | Memory accounting and LRU eviction |
| [persistence.md](docs/persistence.md) | Guarantees, recovery and log format |
| [demo.md](docs/demo.md) | Recording the demonstration |
| [interview-guide.md](docs/interview-guide.md) | Summary of the design, complexity and trade-offs |

## Quick start with Docker

Requires Docker with Compose. The image contains only the server and the C++ runtime
and runs as an unprivileged user.

```sh
git clone https://github.com/Roverang/Quicksilver.git
cd Quicksilver
docker compose up -d --build
docker compose run --rm cli SET greeting "hello world"
docker compose run --rm cli GET greeting
docker compose down
```

This server is ephemeral: its data is gone when it stops. `cli` runs `redis-cli` in a
container of its own. An installed `redis-cli` can connect to port 6379 directly.

For a server that keeps its data in a write-ahead log on a named volume, name both
files:

```sh
export COMPOSE_FILE=compose.yaml:compose.persistent.yaml   # Linux, macOS, WSL
docker compose up -d --build
docker compose run --rm cli SET durable yes
docker compose kill quicksilver                            # SIGKILL
docker compose up -d
docker compose run --rm cli GET durable                    # yes
docker compose down                                        # add -v to delete the data
```

In PowerShell, use
`$env:COMPOSE_FILE = "compose.yaml;compose.persistent.yaml"`.

The port is published on `127.0.0.1` only; `QUICKSILVER_PORT` changes its number. The
server warns that it listens on a non-loopback address, which is necessary inside a
container. There is no authentication, so without Compose, keep the address too:

```sh
docker build -t quicksilver .
docker run --rm -p 127.0.0.1:6379:6379 quicksilver --max-memory 100mb
```

## Demonstration

![Recorded terminal session: SET and GET, expiration, eviction, the log, kill -9 and recovery](docs/images/demo.gif)

This is a recording of `scripts/demo.py`. To run it yourself:

```sh
scripts/check.sh release    # build and test
scripts/demo.py             # add --pause 2 to present or record it
```

The script starts a real server on a free port with a temporary log, and compares
every reply with the expected one. It is also part of the test suite.
[docs/demo.md](docs/demo.md) explains how the recording was made.

<details>
<summary>The same output as text</summary>

```console
== Start with a 1 MB limit and a write-ahead log
$ quicksilver --max-memory 1mb --wal demo.wal
recovered 0 keys from 0 operations

== SET and GET
> SET greeting "hello world"
OK
> GET greeting
"hello world"

== TTL expiration
> SET session abc123 EX 1
OK
> TTL session
(integer) 1
(wait 1.2 seconds)
> GET session
(nil)
> TTL session
(integer) -2

== LRU eviction: three photos fit into 1 MB, a fourth does not
> SET photo:1 (300000 bytes)
OK
> SET photo:2 (300000 bytes)
OK
> SET photo:3 (300000 bytes)
OK
(read greeting and photo:1, which leaves photo:2 as least recently used)
> GET greeting
"hello world"
> GET photo:1
(300000 bytes)
> SET photo:4 (300000 bytes)
OK
> GET photo:2
(nil)
> GET photo:1
(300000 bytes)
evicted_keys: 1

== Write-ahead log, decoded by an independent reader
> SET durable yes
OK
1: set greeting "hello world"
2: set session "abc123"
3: erase session (expired)
4: set photo:1 (300000 bytes)
5: set photo:2 (300000 bytes)
6: set photo:3 (300000 bytes)
7: erase photo:2 (evicted) + set photo:4 (300000 bytes)
8: set durable "yes"

== Forced termination: no chance to save anything
$ kill -9 <server>
server killed

== Restart and recovery
$ quicksilver --max-memory 1mb --wal demo.wal
recovered 5 keys from 8 operations
> GET durable
"yes"
> GET greeting
"hello world"
> GET photo:4
(300000 bytes)
(expired and evicted keys stay gone)
> GET session
(nil)
> GET photo:2
(nil)

All replies were as expected.
```

</details>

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

[CI](https://github.com/Roverang/Quicksilver/actions/workflows/ci.yml) builds every
push on Ubuntu 24.04 and runs all 165 tests in both a release build and a debug build
with AddressSanitizer and UndefinedBehaviorSanitizer. It fails if a test is skipped.
The 165 tests are 150 unit tests and 15 integration tests, including the `redis-cli`
tests, a short crash-recovery run and the demonstration. A separate job builds the
container image and runs [tests/docker/check.sh](tests/docker/check.sh), which checks
both Compose configurations, including recovery after `SIGKILL`.

The last full local run was on 2026-12-28 at `2663be4`, on Ubuntu 26.04 under WSL2
with GCC 15.2:

| Check | Result |
|---|---|
| Release build | 165 of 165 tests passed |
| Debug build with AddressSanitizer and UndefinedBehaviorSanitizer | 165 of 165 tests passed |
| Compiler warnings | None |

**Crash recovery** was tested in two separate campaigns with the
[crash harness](docs/persistence.md#recorded-campaigns), which kills the server,
simulates power failures and checks every recovery:

| Campaign | Code | Crashes | Failures |
|---|---|---|---|
| Phase 6 acceptance, 2026-12-26 | `29ce60b` (`p06`) | 1,300: 1,000 release, 300 with sanitizers | 0 |
| Verification before publication, 2026-12-27 | `9dfde7a` | 600, release | 0 |

A failure means that a recovery broke the guarantees of the sync policy in use:
`always` may lose no acknowledged operation, while `everysec` and `never` may lose
recent ones in a power failure. Real power failures have not been tested.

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
- No performance results have been published. Benchmarking is not finished.
- No replication, clustering, transactions, authentication or encryption.
- `--max-memory` limits the dataset, not the memory of the whole process.

Each design document lists the limitations of its part.

## AI assistance

Quicksilver was developed with assistance from Claude Code for implementation, testing
and documentation. I directed the project scope, development priorities and acceptance
criteria.

## License

[MIT](LICENSE). No code is copied from Redis or from the educational references
([build-your-own.org](https://build-your-own.org/redis/),
[CodeCrafters](https://github.com/codecrafters-io/build-your-own-redis)).
