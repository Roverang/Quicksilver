# Storage engine

`HashTable` maps byte strings to byte strings using separate chaining. `Store`
wraps it and is the only thing commands see.

## Structure

```
current_   [0] ─► entry ─► entry        new entries are added here
           [1]
           ...
draining_  [0]   (already moved)        exists only during a rehash
           [1] ─► entry                 ◄─ drain_index_
           ...
```

Each entry holds a chain pointer, its 64-bit hash, the key, the value, its position
in the [expiration heap](expiration.md) and its [LRU](memory.md) links. The hash
is stored so that a rehash never reads keys and a search compares keys only when
the full hashes match. Bucket counts are powers of two, starting at 16.

## Incremental rehashing

Moving every entry at once would block the single-threaded server for all clients
whenever a large table grows. Instead a second array is allocated and every find,
insert and erase performs 8 units of work, where a unit moves one entry or skips
one empty bucket. Until the old array is empty:

- a key exists in exactly one array, so searches check both;
- new keys go only to the new array, so the old one can only shrink.

Entries are moved one at a time, not one bucket at a time, so a single long chain
cannot make one operation slow. Lookups take part so that a read-only workload
also finishes the rehash and releases the old array.

| | Trigger | New size | Operations to finish | Insertions until growth is due |
|---|---|---|---|---|
| Grow | more than n entries in n buckets | 2n | about n/4 | n |
| Shrink | fewer than n/8 entries in n buckets | n/2 | under n/7 | at least 3n/8 |

A rehash therefore always completes before growth is needed again, so there are
never more than two arrays and the load factor stays at about 1 or below. The gap
between the two thresholds prevents repeated resizing at a boundary.

If allocating the new array fails, the table keeps working at its old size and
retries on a later operation. Failure to allocate an entry itself throws
`std::bad_alloc`, which currently ends the server.

## Complexity

n is the number of entries and L the length of the key in bytes.

| Operation | Expected | Worst case |
|---|---|---|
| Find, insert, update, erase | O(L) | O(n + L), if all keys collide |
| Rehash work inside one operation | O(1) | O(1), plus allocating or freeing an array |
| Destruction | O(n) | O(n) |

The expected cost relies on the hash spreading keys evenly. Quicksilver uses
SipHash-2-4 with a random seed per table, because clients choose the keys: with a
predictable hash, one client could send keys that all collide and make every
operation O(n).

Arrays are allocated with `calloc`. For large arrays the kernel supplies zeroed
pages on first use, so starting a rehash does not write to the whole array.

Space is O(n). On 64-bit Linux with libstdc++ an entry is 104 bytes plus allocator
overhead, and keys or values over 15 bytes each add a separate allocation. Buckets
are 8 bytes each: between 8 and 16 bytes per entry in a table that has only grown,
rising to about 24 while growing, and more after deletions until shrinking catches
up.

## Ownership

The table owns every entry and frees it on erase or destruction, including entries
in either array during a rehash. Bucket arrays never own entries. Entries keep
their address when rehashed, so a value pointer stays valid until that key is
erased. The table is neither copyable nor movable. Chains are freed with a loop, so
a long chain cannot overflow the stack.

## Limitations

- Resizing only advances when operations arrive. An idle table keeps its old
  array, and keeps spare capacity after a mass deletion.
- Entries are separate allocations, which costs cache misses compared with open
  addressing. In exchange, entries have stable addresses, which the expiration
  heap and the LRU list rely on.
- Destroying a very large table at shutdown takes time proportional to its size.
