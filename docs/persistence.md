# Persistence

With `--wal FILE` the server records every change in a write-ahead log and replays
it on startup. Without the option nothing is written to disk.

## Guarantees

An *operation* is one client command together with all evictions and expirations it
caused, or one expired key reclaimed in the background. "Survives" means that the
effect of an operation is present after a restart, if its reply had been sent.

| Event | `--wal-sync always` (default) | `everysec` | `never` |
|---|---|---|---|
| Server crashes or is killed (`SIGKILL`) | Survives | Survives | Survives |
| Power failure or kernel crash | Survives, if the disk honors syncs | May lose the last second or so | May lose anything not yet written back by the kernel, typically up to 30 s |
| Clean shutdown (`SIGTERM`), then power failure | Survives | Survives | Survives |

In every case an operation is recovered completely or not at all, and if one is lost,
so are all later ones.

- **A missing reply means an unknown outcome.** If the connection breaks before the
  reply, the operation may or may not have happened. This cannot be avoided: the
  crash may fall between the sync and the reply.
- **Reads count too.** Replies to reads also wait for the log, so under `always` no
  client sees a value that a crash could still revoke.
- A process crash loses nothing even without a sync, because written data is then in
  the kernel's page cache, which outlives the process.
- `everysec` is not a strict bound: the sync itself takes time, and the event loop
  may be busy when it is due.

**Not covered:**

- Disks, controllers or hypervisors that report a sync as done without doing it.
- Loss or corruption of data that was already synced. Damage is detected, not
  corrected. There is one copy, with no replication.
- Deletion or modification of the file by others. Its checksums detect accidents, not
  tampering.
- Bugs in the server that log the wrong change.
- Real power failures have not been tested, only simulated; see [Testing](#testing).

## How a write becomes durable

```
 loop iteration:  execute requests ─► reclaim expired ─► write log ─► fdatasync ─► send replies
                  (many clients)                         (one write)   (one sync)
```

`Store` reports each change to the log before applying it, and marks where each
operation ends. The records collect in memory until the loop has executed all ready
requests. They are then written and synced once for all clients (group commit), and
only after that are any replies sent. The more clients are waiting, the more
operations share a sync.

The sync runs on the event loop's thread, so nobody is served during it. A background
thread would keep reads fast but would need replies to be held per client until their
sync completes.

Records are written early when more than 1 MiB has collected. That bounds memory and
changes nothing for clients.

## Failures while running

Any failure to write or sync the log ends the server: no pending reply is sent, the
error is printed and the exit status is 1.

- **Why not reply with an error and go on?** The change is already in memory. Undoing
  it would need a second mechanism that is hard to test, and serving it would show
  clients data that a restart loses.
- **Why not retry the sync?** After a failed `fdatasync` Linux may mark the affected
  pages as clean. The next call then succeeds although the data never reached the
  disk.
- Interrupted and short writes are continued. If a write fails midway, for example on
  a full disk, the partial record is cut off, or else dropped by the next recovery.

After the cause is fixed, a restart recovers all acknowledged operations.

## Recovery

Records are checked and applied in order. What happens at the first one that is not
valid depends on whether an interrupted write can explain it:

| Finding | Interpretation | Action |
|---|---|---|
| File ends within a record header, or within a payload whose header is valid | Interrupted write | Drop it, report its size, continue |
| Only zero bytes follow | File was extended, but its data not written | Same |
| File ends within the file header | Creation was interrupted | Start an empty log |
| Checksum mismatch, impossible structure, wrong sequence number | Corruption | Refuse to start and name the position |
| Valid checksums, but the record changes a missing key | Bug or foreign log | Refuse, even with `--wal-repair` |
| Wrong magic number, unknown version | Not our file | Refuse, even with `--wal-repair` |

Corruption is not skipped silently because everything after the damage would be lost
or, worse, applied to the wrong state. A refused file is not modified. `--wal-repair`
accepts the loss explicitly: it keeps the part before the damage and moves the rest
to `FILE.discarded-<offset>`.

A power failure can also look like corruption. If the kernel had written back later
pages of an unsynced record but not earlier ones, the checksum fails and the server
refuses to start. Under `always`, unsynced operations were never acknowledged, so a
repair then loses nothing that was promised. The server cannot tell this case from
damage to synced data, so it leaves the decision to the operator.

After replaying, the log is synced before any client is served. Otherwise clients
could see data that had survived a process crash only in the page cache.

### What is not restored exactly

- **LRU order.** Reads are not logged, since that would turn every read into a disk
  write. After a restart, keys are ordered by their last `SET` or `EXPIRE`. The first
  evictions may therefore remove keys that were read recently. Evictions from before
  the restart are in the log and are never recomputed.
- **Statistics** such as `evicted_keys` start at zero.
- **A lowered `--max-memory`** makes the server evict on startup. These evictions are
  logged like any others.

### Expiration

The log stores deadlines as Unix time in milliseconds, computed from the system date
when the command ran. The server's own deadlines count from boot and would be
meaningless later. Time while the server is down therefore counts, and a key whose
deadline has passed does not reappear.

Reclaimed keys are also logged as deletions, so a key that was once seen as expired
stays gone even if the system date is later set back. For keys that had not been
reclaimed, changing the date between runs shifts the remaining time by the same
amount.

## File format, version 1

All integers are little-endian. Checksums are CRC-32C (Castagnoli; reflected
polynomial `0x82F63B78`, initial value and final XOR `0xFFFFFFFF`).

**File header, 16 bytes**

| Offset | Size | Field |
|---|---|---|
| 0 | 8 | `QSILVWAL` |
| 8 | 4 | Version, 1 |
| 12 | 4 | Checksum of bytes 0–11 |

**Record**, one per operation, directly after one another

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | Payload size, at most 256 MiB |
| 4 | 4 | Checksum of the payload |
| 8 | 8 | Sequence number: 1 for the first record, then increasing by 1 |
| 16 | 4 | Checksum of bytes 0–15 |
| 20 | | Payload: one or more changes |

The header has its own checksum because recovery must trust the size. A damaged size
that points beyond the end of the file would look like an interrupted write, and
everything after it would be dropped silently.

**Changes**

| Type (1 byte) | Fields |
|---|---|
| 1, set | deadline (8), key size (4), value size (4), key, value |
| 2, set deadline | deadline (8), key size (4), key |
| 3, erase | reason (1): 0 command, 1 expired, 2 evicted; key size (4); key |

A deadline is a signed Unix time in milliseconds; the smallest 64-bit value means
none. The reason is informational.

## Testing

- **Unit tests** cut a log at every byte and check that exactly the complete
  operations return, change every byte and check that it is noticed, and simulate
  short writes, a full disk and sync errors.
- **Integration tests** delay and fail syncs in the real server to check that replies
  wait for them and are not sent after a failure. A file size limit causes a real
  partial write.
- **The crash harness**, `tests/integration/crash_harness.py`, runs several random
  clients, kills the server at a random moment or at an exact write or sync, restarts
  it and repeats on the same log. Each client's data must be the result of the first
  *n* of its operations, where *n* is at least the number acknowledged and at most the
  number sent. A separate Python reader written from the format above must agree with
  the server's contents.

A short harness run is part of the test suite, and of every CI run. For a longer one:

```sh
export QUICKSILVER_BIN=~/build/quicksilver/release/quicksilver
export QUICKSILVER_FAULTS=~/build/quicksilver/release/tests/libfault_injection.so
python3 tests/integration/crash_harness.py --campaigns 200 --cycles 5 --seed 1
```

### Recorded campaigns

Two separate campaigns have been recorded. Their crashes are not added up, since they
tested different commits with different settings.

| | Phase 6 acceptance | Verification before publication |
|---|---|---|
| Date | 2026-12-26 | 2026-12-27 |
| Code | `ef23e5b`, tagged `p06` | `ef05be8`, with the same server and harness code |
| Release build | 200 campaigns of 5 crashes, from seed 20000 | 60 campaigns of 5 crashes from seed 1, and 60 from seed 2 |
| Sanitizer build | 60 campaigns of 5 crashes, from seed 20000 | Not run |
| Crashes | 1,300 | 600 |
| Operations acknowledged | 1,799,079 | 810,638 |
| Evictions logged | 68,634 | 39,371 |
| Failed campaigns | 0 | 0 |

`--seed` names the first seed, and each campaign uses the next one. The two halves of
the second campaign therefore share 59 of their 61 seeds. They repeated the same
workloads with different process scheduling, which is weaker evidence than 120
different ones. The two builds of the first campaign share seeds in the same way.

Acknowledged operations were lost only in simulated power failures under `everysec`
or `never`, where that is allowed. The harness fails a campaign for any other loss.

### Limits of the harness

- Power failures are simulated by cutting the file at a random point after the last
  synced byte. Lost or reordered pages within the unsynced part, and real hardware,
  are not covered.
- A seed fixes the workload and the kind of crash but not process scheduling, so a
  failure may not reproduce exactly. The files of a failed campaign are kept.
- Rare interleavings are found by chance. A deliberately introduced bug that split a
  `DEL` of several keys into separate records failed only 2 of 40 campaigns, while the
  test that cuts at every byte finds it each time.
- With a memory limit, the harness checks the order and completeness of logged `SET`s
  rather than full contents, since it cannot predict evictions.

## Limitations

- **The log is never compacted.** It grows with every write, and recovery time grows
  with it, even if the data stays small. Snapshots are not implemented.
- A sync stalls all clients, for as long as the disk takes.
- The whole operation is one record in memory, so a 16 MiB value needs another copy
  while it is being logged.
- `flock` keeps two servers from using the same file on one machine. It may not do so
  on network file systems.
