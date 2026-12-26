# Quicksilver

An in-memory key-value server in C++17 for Linux that speaks a small subset of
the Redis protocol (RESP2). It is an independent implementation built to study
networking, storage and reliability. It is **not** a replacement for Redis.

**Status: Phase 6 of 8.** An epoll event loop, the protocol layer, basic commands,
a custom hash table with incremental rehashing, key expiration, LRU eviction and a
write-ahead log with crash recovery work. The log is not compacted yet.

## Build and test

Requires Linux (or WSL), CMake 3.21+, Ninja, a C++17 compiler and Python 3.
GoogleTest 1.17.0 is downloaded into the build tree if it is not installed.

```sh
scripts/check.sh            # build and test with sanitizers, then in release mode
scripts/check.sh release    # one preset: debug, release or asan
```

Build output goes to `~/build/quicksilver/<preset>`, outside the source tree, so
that sources can live on a Windows drive without slowing down compilation.

The `redis-cli` tests are skipped unless it is on `PATH` or named by `REDIS_CLI`.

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

```console
$ redis-cli SET greeting "hello world"
OK
$ redis-cli GET greeting
"hello world"
$ redis-cli DEL greeting missing
(integer) 1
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

Keys and values are binary-safe. See [docs/design.md](docs/design.md) for the
architecture, limits and known limitations, [docs/storage.md](docs/storage.md) for
the hash table, [docs/expiration.md](docs/expiration.md) for key expiration,
[docs/memory.md](docs/memory.md) for memory accounting and eviction, and
[docs/persistence.md](docs/persistence.md) for the write-ahead log.

## License

[MIT](LICENSE). No code is copied from Redis or from the educational references
([build-your-own.org](https://build-your-own.org/redis/),
[CodeCrafters](https://github.com/codecrafters-io/build-your-own-redis)).
