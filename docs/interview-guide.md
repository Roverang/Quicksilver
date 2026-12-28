# Interview guide

A summary for explaining Quicksilver in an interview. The linked documents have the
details.

## In one minute

> Quicksilver is an in-memory key-value server in C++17 that speaks a subset of the
> Redis protocol. One thread serves all clients through epoll. I wrote the hash table,
> which resizes incrementally so that growth never stalls clients, an indexed heap for
> expiration, exact LRU eviction under a memory limit, and a write-ahead log. Replies
> are sent only after the log is synced, so with the default policy an acknowledged
> write survives a crash. I tested that by killing the server at random moments and at
> exact system calls, and checking every recovery.

## Architecture

The path of a request: `Connection` reads bytes, `RequestParser` turns them into
requests, `Dispatcher` executes them on `Store`, and `Store` reports each change to
`Wal`. One iteration of the event loop:

1. Wait for ready sockets, no longer than the earliest key deadline.
2. Read and execute requests, with a bounded amount of work per client.
3. Reclaim up to 200 expired keys.
4. Write the log and sync it, once for all clients.
5. Send the replies.

Each layer knows only the one below, so the parser is tested without sockets and the
store without a network. See [design.md](design.md).

## Algorithms and complexity

n is the number of keys, or for the heap, of keys with a deadline. L is the key length.

| Part | Technique | Cost |
|---|---|---|
| Lookup, insert, delete | Separate chaining, SipHash-2-4 with a random seed | O(L) expected, O(n + L) worst case |
| Resizing | Two arrays, 8 units of work per operation | O(1) per operation, O(n) in total |
| Expiration | Binary min-heap, with each entry storing its index | O(log n) to change, O(1) to find the earliest |
| Recency | Doubly linked list with links inside the entries | O(1), no allocation |
| Eviction | Remove the oldest end of the list | O(1) for the list, plus O(log n) if the key has a deadline |
| Parsing | Incremental state machine | O(bytes), without reparsing |
| Recovery | Replay of the whole log | Linear in the size of the log, not of the data |

## Decisions and trade-offs

| Decision | Gain | Price |
|---|---|---|
| One thread | Commands are atomic without locks | One core, and a slow command delays everyone |
| Level-triggered epoll | A turn may stop early without losing a socket, which allows fairness | Some extra wakeup results |
| Chaining, not open addressing | Entries keep their address, so the heap and the list can point to them | A cache miss per entry |
| Heap, not sampling as in Redis | Keys are reclaimed in deadline order, and the loop knows when to wake | 16 bytes per expiring key, O(log n) updates |
| Exact LRU, not sampling | Predictable and easy to test | 16 bytes per key, writes on every read |
| Limit on the dataset only | A write fits or not regardless of the table's history | Process memory is higher than the limit |
| Sync on the event loop's thread | Simple, and one sync covers many clients | Nobody is served during a sync |
| Stop if a sync fails | Never claims durability it does not have | Availability |
| Refuse a corrupt log | No silent data loss | An operator must decide on `--wal-repair` |

## Likely questions

**Why not rehash everything at once?** It would block the only thread for O(n). With
two arrays, each operation moves a few entries. A resize always finishes before the
next one is due, so there are never more than two arrays. [storage.md](storage.md)

**Why SipHash rather than something faster?** Clients choose the keys. With a
predictable hash, one client could make all of them collide and turn every operation
into O(n).

**How do you delete an arbitrary key from a heap?** Each entry stores its position in
the heap, which is updated on every swap. The node is found in O(1) and removed in
O(log n), so no outdated nodes stay behind. [expiration.md](expiration.md)

**What exactly is durable?** With `--wal-sync always`, everything acknowledged, if the
disk honors syncs. With `everysec` and `never`, a process crash still loses nothing,
because the page cache outlives the process, but a power failure may lose recent
writes. [persistence.md](persistence.md)

**What if the crash comes after the sync and before the reply?** The write is there
although the client never heard of it. A missing reply means an unknown outcome, so
clients need idempotent retries.

**Why log evictions?** They depend on access order, which is not logged. Recomputing
them during recovery could remove different keys. An eviction and the write that caused
it form one record, so recovery sees both or neither.

**Why not retry a failed `fdatasync`?** Linux may mark the pages clean after the
failure. The retry then succeeds although the data never reached the disk.

**How do you tell a torn write from corruption?** A record cut off by the end of the
file is an interrupted write and is dropped. A wrong checksum before that is corruption,
and the server refuses to start. The header has its own checksum, since a damaged size
would otherwise look like a torn write.

**What stops one client from starving the others?** Limits on bytes and requests per
turn, and a run queue for clients with work left. Once 1 MiB of replies is unsent, the
server stops reading from that client.

**How do you know it works?** Unit tests compare the table and the eviction with simple
models over long random runs. The WAL tests cut a log at every byte and change every
byte. The crash harness kills real servers and checks that each client's data is a
prefix of what it sent. CI runs all but the long crash campaigns on every push, also
with sanitizers. Results are in the [README](../README.md#test-results).

**What did testing teach you?** Random crash tests are not enough. A deliberate bug that
split one `DEL` into several records failed only 2 of 40 campaigns, but the test that
cuts the log at every byte finds it each time.

**What would you do next?** Snapshots with log compaction, because the log and the
recovery time grow without bound. Then syncing on another thread, holding replies back
until the sync completes.

## Be upfront about

- It is a study project, not a replacement for Redis: a few commands, no replication,
  transactions, authentication or encryption.
- **There are no published performance results.** Benchmarking is unfinished. Explain
  complexity and design instead of quoting numbers.
- Power failures are simulated by cutting the unsynced end of the file. Reordered pages
  and real hardware were not tested.
- One operation can still take long: deleting many keys, or evicting many small ones
  for a large value.
- Claude Code assisted with implementation, testing and documentation, as the README
  says. Be ready to say how you worked with it, and to explain any part of the code
  yourself.
