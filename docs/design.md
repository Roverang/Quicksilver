# Design

## Layers

```
 socket ─► Connection ─► RequestParser ─► Dispatcher ─► Store
   ▲           │                              │
   └── output buffer ◄──── resp::write_* ◄────┘

 Server: listener, poll loop, connection lifetimes, shutdown
```

| Component | Responsibility | Does not know about |
|---|---|---|
| `Server` | Accepting, readiness, client limit, shutdown | Protocol, commands |
| `Connection` | One socket, its buffers, backpressure | `poll` |
| `RequestParser` | Bytes to requests, size limits | Sockets, commands |
| `Dispatcher` | Command lookup, arity, execution | Sockets |
| `Store` | The keyspace, on top of `HashTable` | Everything above |

The hash table is described in [storage.md](storage.md).

## Decisions

**Single-threaded `poll` loop.** One thread means commands are atomic without
locks. A blocking one-client-at-a-time server would have been simpler, but any
idle client would block all others. `poll` rescans every connection on each
wakeup, which is O(clients); Phase 3 replaces it with epoll. Only `Server` needs
to change, because `Connection` just exposes `wants_read()`, `wants_write()`,
`on_readable()` and `on_writable()`.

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
flushes existing replies for up to 2 seconds and exits. Received requests that
have not been executed are dropped without a reply.

**Descriptor exhaustion.** If `accept` fails with `EMFILE` the listener remains
readable, which would spin the loop. Accepting is paused for up to 100 ms instead.

## Limits

| Limit | Value |
|---|---|
| Arguments per request | 65,536 |
| Bytes per argument | 16 MiB |
| Bytes per request (sum of arguments) | 32 MiB |
| Unsent replies before throttling | 1 MiB, plus the reply that crosses it |

## Known limitations

- Total memory is unbounded until Phase 5.
- Memory is bounded per connection, not globally: many clients that each send
  large partial requests can still exhaust it.
- Idle connections are never timed out.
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

The hash table is also compared with `std::unordered_map` over long random
operation sequences, using both the real hash and a deliberately weak one.
