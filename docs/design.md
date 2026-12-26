# Design

## Layers

```
 socket ─► Connection ─► RequestParser ─► Dispatcher ─► Store
   ▲           │                              │
   └── output buffer ◄──── resp::write_* ◄────┘

 Server       event loop, listener, run queue, shutdown
 Epoll        readiness notification
 ClientTable  owns connections, resolves tokens
```

| Component | Responsibility | Does not know about |
|---|---|---|
| `Server` | Event loop, accepting, client limit, shutdown | Protocol, commands |
| `ClientTable` | Client ownership and identity | Event loop policy |
| `Connection` | One socket, its buffers, backpressure | `epoll` |
| `RequestParser` | Bytes to requests, size limits | Sockets, commands |
| `Dispatcher` | Command lookup, arity, execution | Sockets |
| `Store` | The keyspace, expiration and eviction, on top of `HashTable`, `ExpirationHeap` and `LruList` | Everything above and the log |
| `Wal` | Logs changes that `Store` reports through `MutationListener`, and replays them | Sockets, commands |

The hash table is described in [storage.md](storage.md), expiration in
[expiration.md](expiration.md). `Server` also calls `Store` directly to reclaim
expired keys between client turns. Memory accounting and eviction are described in
[memory.md](memory.md), the write-ahead log in [persistence.md](persistence.md).

## Decisions

**Single-threaded event loop.** One thread means commands are atomic without
locks. The cost is that one slow command delays every client, and only one core is
used for commands.

**Level-triggered epoll.** The kernel tracks which sockets are ready, so a wakeup
costs O(ready clients) rather than O(all clients) as with `poll`. Level triggering
keeps reporting a socket until it is drained, so a turn may stop early without
losing track of it. Edge triggering would save some `epoll_wait` results but would
require reading until `EAGAIN` every time, which works against fairness.

**Interest follows state.** A client is registered for `EPOLLOUT` only while it has
unsent replies, because an idle socket is almost always writable and would wake the
loop constantly. It is registered for `EPOLLIN` only while it may read. `epoll_ctl`
is called only when the set changes. Replies are first written directly, so a
client that keeps up never needs `EPOLLOUT`.

**Fairness.** Each loop iteration gives a client at most one socket turn and one
backlog turn. A turn reads at most 64 KiB, executes at most 256 requests, stops
executing at 1 MiB of unsent replies and writes at most 1 MiB. Requests left in a
user-space buffer produce no socket events, so such clients wait in a run queue and
the loop does not sleep until it is empty.

**Replies are sent last.** An iteration first executes the requests of all ready
clients and only then sends their replies. In between, the write-ahead log is
committed once for all of them.

**Stale events.** The kernel reuses descriptor numbers at once, so an event or queue
entry naming only a descriptor could reach the wrong client. Each client has a
token made of its descriptor and a 32-bit generation number. Tokens of departed
clients match nothing.

**Disconnects.** `EPOLLERR` and `EPOLLHUP` are not interpreted directly. They
trigger the pending read or write, whose return value gives the exact condition. A
client that only closes its sending side still receives its remaining replies.

**Incremental parser.** TCP delivers a byte stream, so a request can be split
anywhere. The parser is a state machine that consumes each header and argument
once complete. A large value arriving in many segments costs one size comparison
per segment rather than a reparse.

**Lengths are claims, not facts.** Declared counts and lengths are checked against
limits before use and never trigger a matching allocation up front.

**Backpressure.** Once 1 MiB of replies is unsent, a connection stops executing
and reading. TCP flow control then slows the client. Buffered requests resume
when output drains, even if no further input arrives.

**Protocol errors close the connection.** After a framing error the start of the
next request is unknown, and guessing could execute attacker-controlled data.
Command errors (unknown name, wrong arity) leave the connection open.

**No inline commands.** Redis also accepts plain-text lines such as `PING\r\n`.
Requiring RESP arrays means that a browser tricked into sending an HTTP request
to the port cannot run commands. The cost is that typing into `nc` by hand, and
the `PING_INLINE` test of `redis-benchmark`, do not work.

**Shutdown.** The signal handler only writes to an eventfd, which is
async-signal-safe. The loop then closes the listener, stops executing requests,
commits the log, flushes existing replies for up to 2 seconds and exits. Received requests that
have not been executed are dropped without a reply.

**Descriptor exhaustion.** If `accept` fails with `EMFILE` the listener remains
readable, which would spin the loop. Accepting is paused for 100 ms instead. At
startup the server raises its soft descriptor limit to fit `--max-clients`.

## Limits

| Limit | Value |
|---|---|
| Arguments per request | 65,536 |
| Bytes per argument | 16 MiB |
| Bytes per request (sum of arguments) | 32 MiB |
| Unsent replies before throttling | 1 MiB, plus the reply that crosses it |

## Known limitations

- Memory is bounded per connection, not globally: many clients that each send
  large partial requests can still exhaust it.
- Idle connections are never timed out.
- Turns are bounded by request count and bytes, not time. One expensive request,
  such as a `DEL` with 65,536 keys or a 16 MiB `GET`, runs to completion.
- One thread executes all commands, so throughput does not scale with cores.
- `GET` copies the value into the output buffer.
- When a connection is closed for a protocol error, or refused by the client
  limit, while more input is in flight, the kernel may send a reset and the
  client may not see the error message.
- Only RESP2 is supported. `redis-cli` works, but its command hints are limited
  because `COMMAND DOCS` is not implemented.

## Testing

Unit tests cover each layer; `Connection` is driven over a socketpair with a tiny
send buffer to force partial writes. Integration tests run the real binary and use
a separate RESP client written in Python, so a codec bug cannot cancel itself out.
Every integration test also requires the server to exit cleanly, so a crash or a
sanitizer report fails the test.

Stress tests hold 5,000 connections, churn through thousands more, and mix in slow,
greedy and corrupted clients. They read `/proc` to check descriptors, memory, CPU
use and the epoll registrations the kernel actually holds.

The hash table is also compared with `std::unordered_map` over long random
operation sequences, using both the real hash and a deliberately weak one.
