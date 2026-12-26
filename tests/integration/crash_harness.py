#!/usr/bin/env python3
"""Crash testing: kills the server at random points and checks what it recovers.

A campaign uses one log file through several cycles of: start the server, run
concurrent random clients, kill it, optionally simulate a power failure, restart,
verify. Everything random derives from the campaign's seed, but thread and process
scheduling does not, so a seed reproduces the kind of crash, not its exact timing.

What is checked after each crash:

* Prefix consistency. The log is ordered, so each client's surviving keys must be
  exactly the result of its first n operations, for a single n that is at least the
  number acknowledged and at most the number sent. This covers lost acknowledged
  writes, resurrected or reordered writes, and partially applied commands. The
  operations between the two numbers may or may not have happened.
* If acknowledged writes may be lost (a power failure without --wal-sync always),
  the same with any n from 0.
* With a memory limit the server also drops keys on its own. Then the log must hold
  an unbroken prefix of each client's SETs, with the same bounds on its length, and
  restarting must not evict anything again.
* The server's contents equal what an independent reader derives from the log.

A power failure is simulated by cutting the log at a random point after the end of
the last fdatasync. This models losing unsynced data at the end of the file. It does
not model a disk that acknowledges a sync without performing it, or that corrupts
data already written.
"""

import argparse
import collections
import dataclasses
import multiprocessing
import os
import random
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback

from harness import BINARY, Client, encode, fault_environment
from wal_reader import read_operations, replay

WORKERS = 4
CLOCK_SLACK = 0.02  # Seconds; covers rounding and the time within one command.
MAX_CYCLE_SECONDS = 1.0


class Violation(Exception):
    """The server broke one of its guarantees."""


def require(condition, message):
    if not condition:
        raise Violation(message)


@dataclasses.dataclass
class Value:
    data: bytes
    # The key expires at some moment between these, by the wall clock.
    earliest: float = None
    latest: float = None

    def is_volatile(self):
        return self.earliest is not None and self.latest - time.time() < 50


@dataclasses.dataclass
class Operation:
    args: tuple
    sent_at: float
    replied_at: float = None

    def apply(self, state, crashed_at):
        latest_execution = self.replied_at or crashed_at
        name, key = self.args[0], self.args[1]
        if name == "SET":
            value = Value(self.args[2])
            if len(self.args) > 3:
                ttl = self.args[4] / 1000
                value.earliest, value.latest = self.sent_at + ttl, latest_execution + ttl
            state[key] = value
        elif name == "EXPIRE" and key in state:
            ttl = self.args[2]
            state[key] = Value(state[key].data, self.sent_at + ttl, latest_execution + ttl)
        elif name == "DEL":
            for deleted in self.args[1:]:
                state.pop(deleted, None)


class Worker:
    """One client with its own keys, so that it alone determines their contents."""

    def __init__(self, name, rng, evicting, delete_heavy):
        self.rng = rng
        self.delete_heavy = delete_heavy
        self.evicting = evicting
        self.keys = [f"{name}:{i}".encode() for i in range(80 if evicting else 12)]
        self.name = name
        self.base = {}          # Contents verified after the previous crash.
        self.operations = []    # Sent since then.
        self.acknowledged = 0
        self.values_created = 0
        self.failure = None

    def make_operation(self, state):
        """Picks a request whose effect is certain, given the expected state."""
        rng = self.rng
        key = rng.choice(self.keys)
        volatile = key in state and state[key].is_volatile()
        # Small values and large DELs make it likely that a crash falls within a DEL.
        choice = rng.choice([0.5, 0.5, 0.5, 0.5, 0.7]) if self.delete_heavy else rng.random()
        if choice < 0.55 or (choice < 0.65 and volatile):
            self.values_created += 1
            size = rng.choice([0, 5, 50, 300, 1000]) + (rng.random() < 0.02) * 60_000
            if self.delete_heavy:
                size = 0
            data = f"{self.name}/{self.values_created}/".encode() + b"." * (
                min(size, 1000) if self.evicting else size)
            options = ()
            if rng.random() < 0.3:
                options = ("PX", rng.choice([30, 200, 1000, 100_000]))
            return ("SET", key, data, *options)
        if choice < 0.65:
            return ("EXPIRE", key, rng.choice([1, 100, 200]))
        if choice < 0.8:
            return ("DEL", *rng.sample(self.keys, 6 if self.delete_heavy else rng.randrange(1, 5)))
        return ("GET", key)

    def check_reply(self, operation, state, reply):
        name, key = operation.args[0], operation.args[1]
        if name == "SET":
            require(reply == "OK", f"SET replied {reply}")
        elif name == "GET":
            expected = state.get(key)
            allowed = [expected.data] if expected else [None]
            if expected and (self.evicting or (expected.earliest is not None and
                                               time.time() > expected.earliest - CLOCK_SLACK)):
                allowed.append(None)
            require(reply in allowed, f"GET {key} replied {reply!r:.60}, expected {expected}")

    def run(self, port):
        """Sends random pipelines until the connection breaks."""
        state = dict(self.base)
        try:
            with Client(port) as client:
                while True:
                    batch = []
                    for _ in range(self.rng.choice([1, 1, 5, 40])):
                        operation = Operation(self.make_operation(state), time.time())
                        batch.append((operation, dict(state)))
                        operation.apply(state, time.time() + 1)
                        self.operations.append(operation)
                    client.send(b"".join(encode(*o.args) for o, _ in batch))
                    for operation, before in batch:
                        reply = client.reply()
                        operation.replied_at = time.time()
                        self.acknowledged += 1
                        self.check_reply(operation, before, reply)
        except (EOFError, ConnectionError):
            pass
        except BaseException as e:
            self.failure = e

    def find_prefix(self, observed, observed_from, observed_to, crashed_at, minimum):
        """Returns n such that the first n operations explain what was observed."""

        def matches(state):
            for key in self.keys:
                expected, actual = state.get(key), observed[key]
                if expected is None:
                    if actual is not None:
                        return False
                elif actual is None:
                    if expected.latest is None or observed_to < expected.earliest - CLOCK_SLACK:
                        return False
                else:
                    if actual[0] != expected.data or (actual[1] is None) != (
                            expected.earliest is None):
                        return False
                    if actual[1] is not None and not (
                            expected.earliest - CLOCK_SLACK <= actual[1] <=
                            expected.latest + CLOCK_SLACK and
                            observed_from < expected.latest + CLOCK_SLACK):
                        return False
            return True

        state = dict(self.base)
        for n in range(len(self.operations) + 1):
            if n > 0:
                self.operations[n - 1].apply(state, crashed_at)
            if n >= minimum and matches(state):
                return n, state
        raise Violation(f"client {self.name}: no prefix of {minimum}..{len(self.operations)} "
                        f"operations explains the recovered state")


class Campaign:
    def __init__(self, seed):
        self.seed = seed
        rng = self.rng = random.Random(seed)
        self.policy = rng.choice(["always", "always", "everysec", "never"])
        self.limit = rng.choice([None, 60_000])
        self.power_failures = rng.random() < 0.5
        self.delete_heavy = self.limit is None and rng.random() < 0.5
        self.directory = tempfile.mkdtemp(prefix="quicksilver-crash-")
        self.wal = os.path.join(self.directory, "wal")
        self.synced_size_file = os.path.join(self.directory, "synced")
        self.workers = [Worker(f"w{n}", random.Random(rng.random()), self.limit is not None,
                               self.delete_heavy)
                        for n in range(WORKERS)]
        self.operations_verified = 0  # Operations in the log at the last check.
        self.stats = collections.Counter()
        self.process = None

    def __str__(self):
        return (f"seed {self.seed}: --wal-sync {self.policy}, limit {self.limit}, "
                f"{'power failures' if self.power_failures else 'process crashes'}"
                f"{', delete-heavy' if self.delete_heavy else ''}")

    def start(self, **faults):
        """Returns the server and its port, or None if it was killed while starting."""
        arguments = [BINARY, "--port", "0", "--wal", self.wal, "--wal-sync", self.policy]
        if self.limit is not None:
            arguments += ["--max-memory", str(self.limit)]
        environment = fault_environment(synced_size_file=self.synced_size_file, **faults)
        process = subprocess.Popen(arguments, env=environment, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True)
        self.process = process
        line = process.stdout.readline()
        return process, int(line.rsplit(":", 1)[1]) if line else None

    def choose_crash(self):
        """Returns a delay for an external kill, and faults for an internal one."""
        kinds = ["timer", "write"] + (["before_sync", "after_sync"] * 2
                                      if self.policy == "always" else ["write"])
        kind = self.rng.choice(kinds)
        self.stats[f"crash: {kind}"] += 1
        if kind == "timer":
            return self.rng.uniform(0, 0.3), {}
        count = int(self.rng.triangular(1, 80, 1))
        if kind == "write":
            return MAX_CYCLE_SECONDS, {"kill_at_write": count,
                                       "kill_write_percent": self.rng.randrange(101)}
        return MAX_CYCLE_SECONDS, {f"kill_{kind}": count}

    def crash(self):
        """Runs the workload until the server dies and returns the time of death."""
        delay, faults = self.choose_crash()
        process, port = self.start(**faults)
        if port is not None:
            threads = [threading.Thread(target=w.run, args=(port,)) for w in self.workers]
            for t in threads:
                t.start()
            try:
                process.wait(timeout=delay)
            except subprocess.TimeoutExpired:
                process.kill()
        _, stderr = process.communicate()
        crashed_at = time.time()
        if port is not None:
            for t in threads:
                t.join()
        require(process.returncode == -signal.SIGKILL,
                f"server exited by itself with {process.returncode}: {stderr}")
        for w in self.workers:
            if w.failure is not None:
                raise w.failure
        return crashed_at

    def fail_power(self):
        size = os.path.getsize(self.wal)
        try:
            with open(self.synced_size_file, "rb") as f:
                synced = min(size, struct.unpack("q", f.read(8))[0])
        except FileNotFoundError:
            synced = 0  # Killed before the first sync.
        cut = self.rng.choice([synced, self.rng.randint(synced, size)])
        os.truncate(self.wal, cut)
        self.stats["bytes lost in power failures"] += size - cut

    def verify(self, crashed_at):
        with open(self.wal, "rb") as f:
            operations = read_operations(f.read())
        process, port = self.start()
        if port is None:
            raise Violation("server did not start: " + process.communicate()[1])
        with Client(port) as client:
            info = client.call("INFO").decode()
            observed_from = time.time()
            keys = [key for w in self.workers for key in w.keys]
            client.send(b"".join(encode("GET", k) + encode("TTL", k) for k in keys))
            answers = {key: (client.reply(), client.reply()) for key in keys}
            observed_to = time.time()

        # Against the independent reader. It also supplies exact deadlines.
        logged = replay(operations)
        observed = {}
        for key in keys:
            value, ttl = answers[key]
            expected = logged.get(key)
            if expected is None or (expected[1] is not None and
                                    expected[1] / 1000 < observed_from - CLOCK_SLACK):
                require(value is None, f"{key} should not exist but is {value!r:.60}")
            elif value is None:
                require(expected[1] is not None and
                        expected[1] / 1000 < observed_to + CLOCK_SLACK, f"{key} is missing")
            else:
                require(value == expected[0], f"{key} differs from the log")
                if expected[1] is None:
                    require(ttl == -1, f"{key} has TTL {ttl} instead of none")
                else:
                    require(ttl == -2 or abs(expected[1] / 1000 - observed_to - ttl) < 2,
                            f"{key} has TTL {ttl}")
            observed[key] = None if value is None else (
                value, None if expected[1] is None else expected[1] / 1000)

        acknowledged_may_be_lost = self.power_failures and self.policy != "always"
        for w in self.workers:
            minimum = 0 if acknowledged_may_be_lost else w.acknowledged
            if self.limit is None:
                survived, w.base = w.find_prefix(observed, observed_from, observed_to,
                                                 crashed_at, minimum)
                self.stats["unacknowledged operations that survived"] += max(
                    0, survived - w.acknowledged)
                self.stats["acknowledged operations lost (allowed)"] += max(
                    0, w.acknowledged - survived)
            else:
                self.verify_logged_sets(w, operations, minimum)
                w.base = {key: Value(o[0], o[1], o[1]) for key in w.keys if (o := observed[key])}
            self.stats["operations sent"] += len(w.operations)
            self.stats["operations acknowledged"] += w.acknowledged
            w.operations, w.acknowledged = [], 0
        if self.limit is not None:
            fields = dict(line.split(":", 1) for line in info.split("\r\n") if ":" in line)
            require(int(fields["used_memory_dataset"]) <= self.limit, "limit exceeded")
            require(fields["evicted_keys"] == "0", "recovery evicted keys")
            self.stats["evictions logged"] += sum(
                change[0] == "erase" and change[2] == 2
                for o in operations[self.operations_verified:] for change in o)
        self.operations_verified = len(operations)
        process.kill()  # Recovery itself must be repeatable after a crash, too.
        process.communicate()

    def verify_logged_sets(self, worker, operations, minimum):
        prefix = f"{worker.name}/".encode()
        logged = [change[2] for o in operations[self.operations_verified:] for change in o
                  if change[0] == "set" and change[2].startswith(prefix)]
        sent = [o.args[2] for o in worker.operations if o.args[0] == "SET"]
        acknowledged = sum(o.args[0] == "SET" for o in worker.operations[:minimum])
        require(logged == sent[:len(logged)], f"client {worker.name}: SETs reordered or missing")
        require(len(logged) >= acknowledged,
                f"client {worker.name}: {acknowledged - len(logged)} acknowledged SETs lost")

    def run(self, cycles):
        for _ in range(cycles):
            crashed_at = self.crash()
            if self.power_failures:
                self.fail_power()
            self.verify(crashed_at)
            self.stats["crashes"] += 1
        shutil.rmtree(self.directory)


def run_campaign(arguments):
    seed, cycles = arguments
    campaign = Campaign(seed)
    try:
        campaign.run(cycles)
        return str(campaign), campaign.stats, None
    except BaseException:
        if campaign.process is not None and campaign.process.poll() is None:
            campaign.process.kill()
        return str(campaign), campaign.stats, (
            f"{traceback.format_exc()}Files kept in {campaign.directory}")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--campaigns", type=int, default=20)
    parser.add_argument("--cycles", type=int, default=5, help="crashes per campaign")
    parser.add_argument("--seed", type=int, default=1, help="seed of the first campaign")
    parser.add_argument("--jobs", type=int, default=4, help="campaigns run in parallel")
    options = parser.parse_args()

    total, failures = collections.Counter(), 0
    seeds = range(options.seed, options.seed + options.campaigns)
    with multiprocessing.Pool(options.jobs) as pool:
        for name, stats, error in pool.imap_unordered(run_campaign,
                                                      [(s, options.cycles) for s in seeds]):
            total += stats
            if error:
                failures += 1
                print(f"FAILED {name}\n{error}", flush=True)
    print(f"{options.campaigns} campaigns, {failures} failed")
    for name, count in sorted(total.items()):
        print(f"  {name}: {count}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
