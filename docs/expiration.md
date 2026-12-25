# Key expiration

## Guarantee

A key is never visible to a client once its deadline has passed, even if its
memory has not been reclaimed yet. Deadlines have millisecond resolution.

## Two ways of reclaiming

**Lazy.** Every access goes through `Store::find_live`, which compares the deadline
with the clock and destroys the entry if it has passed. This alone provides the
guarantee above, but would keep keys that nobody reads forever.

**Active.** The event loop sleeps no longer than the earliest deadline and reclaims
up to 200 due keys per iteration, earliest first. If more are due, the next
iteration does not sleep, so expiration and clients alternate until none are left.
With no deadlines there is no timer and no wakeup.

Redis samples random keys instead. The heap costs 16 bytes per expiring key and
O(log n) updates; in exchange, keys are reclaimed in deadline order and the loop
knows exactly when to wake.

## Indexed heap

`ExpirationHeap` is a binary min-heap of deadline and entry pointer. Each entry
stores its index in the heap, so the node for any key is found in O(1).

A heap without indexes has to leave outdated nodes behind when a deadline changes,
and recognize them later. Here an entry has at most one node:

| Event | Effect on the heap |
|---|---|
| `SET` without expiration | Node removed |
| `SET` with `EX` or `PX`, or `EXPIRE` | Node added, or its deadline changed in place |
| `DEL`, lazy or active reclaiming | Node removed before the entry is destroyed |

Pointers in the heap cannot dangle: entries keep their address during a rehash, and
`Store::destroy` is the only place that destroys one.

## Complexity

n is the number of keys with a deadline.

| Operation | Cost beyond the hash table lookup |
|---|---|
| `GET`, `TTL` | O(1); O(log n) if the key turns out to be expired |
| `SET`, `EXPIRE`, `DEL` | O(log n); O(1) if the key has and gets no deadline |
| Earliest deadline | O(1) |
| Active reclaiming | O(log n) per key, at most 200 keys per iteration |

Adding a deadline is amortized: the heap array occasionally doubles, which copies
16 bytes per node.

## Durations

| Input | `EXPIRE key s` | `SET key value EX s` or `PX ms` |
|---|---|---|
| Positive | Sets the deadline | Sets the deadline |
| Zero or negative | Deletes the key, returns 1 | `invalid expire time` |
| Not a 64-bit integer | `value is not an integer or out of range` | Same |
| Magnitude above 2^62 ms | `invalid expire time` | Same |

An error never changes the key. The limit of about 146 million years is half of the
64-bit range, so that adding a duration to the current time cannot overflow.

`TTL` returns -2 for a missing key, -1 for a key without a deadline, and otherwise
the remaining time rounded to the nearest second. It can therefore return 0 for a
key with under half a second left. These rules follow Redis.

## Clock, and what it means for persistence

Deadlines use `CLOCK_BOOTTIME`. Like `CLOCK_MONOTONIC`, it is not affected by
changes to the system date, so a clock correction cannot expire or prolong keys. It
differs in counting time spent suspended, so a key does not outlive its TTL because
a laptop was asleep.

Its values count from boot and mean nothing in another boot. Phase 6 must therefore:

- never write a `Store` deadline to disk;
- log the absolute wall-clock deadline (Unix milliseconds), computed when the
  command runs. Logging the relative TTL would restart it at every recovery;
- on recovery, convert back using the remaining wall-clock time, and treat keys
  whose deadline has passed as deleted;
- accept that wall-clock changes while the server is down shift deadlines by the
  same amount. Logging reclaimed keys as deletions would keep a clock set backwards
  from reviving them.

## Limitations

- `PEXPIRE`, `PTTL`, `PERSIST`, `EXPIREAT` and the `NX`, `XX`, `GT`, `LT` and
  `KEEPTTL` options are not implemented.
- The limit of 200 keys bounds their number, not their size: freeing many very large
  values takes longer.
- Under constant load, keys may be reclaimed later than their deadline, though they
  are never visible. If keys expire faster than 200 per iteration, memory use lags
  behind.
- After a system resume, active reclaiming may start late, because epoll timeouts
  do not count suspended time.
- The heap array does not shrink after a mass expiration.
