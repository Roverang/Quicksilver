# Memory management

`--max-memory` limits the memory used by the dataset. When a write needs room, the
store first reclaims expired keys and then evicts the least recently used ones.

## What is counted

`INFO memory` reports three different numbers:

| Field | Contents | Limited |
|---|---|---|
| `used_memory_dataset` | Entries and their key and value buffers | Yes |
| `used_memory_index` | Bucket arrays and the expiration heap array | No |
| `used_memory_rss` | Physical memory of the whole process | No |

**Dataset.** One key costs `sizeof(Entry)` (104 bytes on 64-bit Linux with
libstdc++) plus, for the key and the value separately, `capacity + 1` bytes if the
string is longer than 15 bytes. Shorter strings are stored inside the entry. The
cost is computed from the entry itself whenever it is added, changed or removed, so
the total is exact and cannot drift or underflow.

**Index.** These arrays are reported at their full allocated size, including unused
capacity and, during a rehash, both bucket arrays:

- Buckets take 8 to 16 bytes per key in a table that has only grown and about 24
  while it grows. After mass deletion the table shrinks in steps as operations
  arrive, and until then spare capacity remains.
- The heap takes 16 bytes per expiring key, plus spare capacity. It halves when a
  quarter full.

They are not limited because evicting keys does not free them at once, and because
they grow in jumps: doubling the bucket array of a million-key table would suddenly
have to evict about 16 MB of valid keys. Limiting only the dataset means that a
write fits or not regardless of the table's history.

**Everything else** appears only in the resident size: allocator overhead (8 bytes
and rounding per allocation, and fragmentation), client buffers, code and stacks.
Client buffers can be large: see the per-connection limits in [design.md](design.md).

Plan for more physical memory than the limit. The overhead is proportionally
highest for small values. `INFO memory` shows the actual ratio.

## Eviction

A `SET` proceeds in this order:

1. Compute the new cost. If it exceeds the whole limit, reply with an `OOM` error.
   Nothing is changed or evicted, and an existing value stays.
2. Mark an existing key as most recently used, so that it cannot be evicted to make
   room for its own new value.
3. While the result would exceed the limit, remove the key with the earliest passed
   deadline, or if there is none, the least recently used key.
4. Store the value.

The limit therefore holds at all times, not just between commands.

`GET`, `SET` and `EXPIRE` count as use. `TTL` does not, as in Redis.

## Exact LRU

Entries form a doubly linked list in order of use, with the links stored in the
entries. Every step is O(1) and allocates nothing:

| Event | List operation |
|---|---|
| New key | Add at the newest end |
| `GET`, `SET`, `EXPIRE` | Move to the newest end |
| `DEL`, expiration, eviction | Unlink |
| Choosing a key to evict | Read the oldest end |

Redis samples a few keys and evicts the oldest of those, which saves the two
pointers per key. Exact order costs 16 bytes per key and, on each access, writes to
neighboring entries that are often not in the CPU cache.

`Store::destroy` is the only function that destroys an entry. It removes the entry
from the list and the heap first, so neither can be left with a dangling pointer.

## Preparing for the write-ahead log

`Store` reports each change to a `MutationListener` immediately before applying it.
The log in Phase 6 will be such a listener.

- **Evictions and expirations are reported as removals.** They depend on access
  order and time, which recovery cannot reconstruct, so they must be logged
  explicitly. Replaying the reports in order reproduces the keyspace; the randomized
  tests check this.
- **Order.** The evictions for a write are reported before the write, so every
  prefix of the log is a state that respected the limit.
- **Failure.** If the listener throws, that change is not applied. Changes reported
  before it, such as some evictions, remain both logged and applied.
- **One command can cause several records**, and a read can cause one by finding an
  expired key. A durable reply has to wait for all of them.
- **Deadlines** are reported as durations; see [expiration.md](expiration.md).
- Reads are not reported. After recovery the order of use will be that of the last
  write to each key.
- If the server restarts with a lower limit, recovery has to evict, and log it.

## Limitations

- One write evicts as many keys as it needs, without yielding. Making room for a
  16 MiB value among tiny keys removes over 150,000 of them and takes tens of
  milliseconds, during which no client is served.
- The limit cannot be changed while the server runs, and LRU over all keys is the
  only policy.
- Memory for a value is allocated while its request is received, before the limit is
  checked.
- The limit does not bound physical memory, as described above.
