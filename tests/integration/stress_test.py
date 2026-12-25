"""Event loop tests under load: many, slow, greedy and hostile clients."""

import glob
import multiprocessing
import random
import re
import resource
import socket
import struct
import sys
import threading
import time
import unittest

from harness import Client, ReplyError, ServerTestCase, encode

EPOLLIN, EPOLLOUT = 0x1, 0x4
CLOSE_WITH_RST = struct.pack("ii", 1, 0)  # SO_LINGER: on, zero seconds.


def run_threads(count, target):
    """Runs target(0..count-1) concurrently and re-raises the first failure."""
    errors = []

    def guarded(n):
        try:
            target(n)
        except BaseException as e:
            errors.append(e)

    threads = [threading.Thread(target=guarded, args=(n,)) for n in range(count)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    if errors:
        raise errors[0]


class ScaleTest(ServerTestCase):
    def test_five_thousand_simultaneous_connections(self):
        count = 5000
        _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        if hard < count + 100:
            self.skipTest("hard descriptor limit too low")
        resource.setrlimit(resource.RLIMIT_NOFILE, (count + 100, hard))
        process = self.start("--max-clients", str(count))
        baseline = self.open_descriptors(process)
        clients = [Client(self.port) for _ in range(count)]
        try:
            for _ in range(2):
                for i, c in enumerate(clients):  # All requests are in flight at once.
                    c.send(encode("ECHO", i))
                for i, c in enumerate(clients):
                    self.assertEqual(c.reply(), str(i).encode())
            self.assertEqual(self.open_descriptors(process), baseline + count)
            before = self.cpu_seconds(process)
            time.sleep(0.5)
            self.assertLess(self.cpu_seconds(process) - before, 0.1, "idle clients cost CPU")
        finally:
            for c in clients:
                c.__exit__()
        self.eventually(lambda: self.open_descriptors(process) == baseline, "descriptors leaked")

    def test_connection_churn_with_descriptor_reuse(self):
        process = self.start()
        baseline = self.open_descriptors(process)

        def churn(n):
            rng = random.Random(n)
            for i in range(300):
                with Client(self.port) as c:
                    # Leftovers from an earlier client on the same descriptor
                    # would corrupt this exchange.
                    token = f"{n}:{i}"
                    self.assertEqual(c.call("ECHO", token), token.encode())
                    ending = rng.randrange(4)
                    if ending == 0:
                        c.send(encode("SET", "partial", token)[:rng.randrange(1, 30)])
                    elif ending == 1:
                        c.send(encode("PING") * 50)  # Leave without reading.
                    elif ending == 2:
                        c.send(encode("PING") * 50)
                        c.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, CLOSE_WITH_RST)

        run_threads(10, churn)
        self.eventually(lambda: self.open_descriptors(process) == baseline, "descriptors leaked")
        self.assertEqual(self.client().call("PING"), "PONG")


class SlowClientTest(ServerTestCase):
    def registrations(self, process):
        """Events registered with epoll per descriptor, as seen by the kernel."""
        result = {}
        for path in glob.glob(f"/proc/{process.pid}/fdinfo/*"):
            try:
                with open(path) as info:
                    for fd, events in re.findall(r"^tfd:\s*(\d+) events:\s*([0-9a-f]+)",
                                                 info.read(), re.MULTILINE):
                        result[int(fd)] = int(events, 16) & (EPOLLIN | EPOLLOUT)
            except FileNotFoundError:
                pass
        return result

    def test_write_interest_exists_only_while_output_is_pending(self):
        process = self.start()
        others = set(self.registrations(process))
        c = self.client()
        c.call("SET", "big", b"x" * 16_000_000)

        def interest():
            (events,) = [e for fd, e in self.registrations(process).items() if fd not in others]
            return events

        self.assertEqual(interest(), EPOLLIN)
        c.send(encode("GET", "big"))
        self.eventually(lambda: interest() == EPOLLOUT, "expected to wait only for writability")
        before = self.cpu_seconds(process)
        time.sleep(0.5)
        self.assertLess(self.cpu_seconds(process) - before, 0.1, "spinning on a blocked client")
        self.assertEqual(len(c.reply()), 16_000_000)
        self.eventually(lambda: interest() == EPOLLIN, "write interest was not dropped")

    def test_many_slow_readers(self):
        process = self.start()
        healthy = self.client()
        value = random.Random(3).randbytes(1_000_000)
        healthy.call("SET", "big", value)
        slow = [self.client() for _ in range(40)]
        for c in slow:
            c.send(encode("GET", "big") * 10)  # 400 MB of replies in total.
        for i in range(200):
            self.assertEqual(healthy.call("ECHO", i), str(i).encode())
        # At most the high-water mark plus one reply each, i.e. about 80 MB.
        self.assertLess(self.rss_kb(process), 250_000)

        def drain(n):
            for _ in range(10):
                self.assertTrue(slow[n].reply() == value)
            self.assertEqual(slow[n].call("PING"), "PONG")

        run_threads(len(slow), drain)

    def test_slow_writers(self):
        self.start()
        healthy = self.client()
        slow = [self.client() for _ in range(50)]
        wires = [encode("SET", f"slow:{i}", f"value {i}") for i in range(len(slow))]
        for position in range(max(map(len, wires))):
            for c, wire in zip(slow, wires):
                c.send(wire[position:position + 1])
            self.assertEqual(healthy.call("PING"), "PONG")
        for i, c in enumerate(slow):
            self.assertEqual(c.reply(), "OK")
            self.assertEqual(healthy.call("GET", f"slow:{i}"), f"value {i}".encode())


def greedy_client(port, stop, received):
    """Always has thousands of requests queued and reads as fast as it can."""
    request = encode("GET", "medium") * 2000
    with Client(port) as c:
        def feed():
            try:
                while not stop.is_set():
                    c.send(request)
            except OSError:
                pass  # The socket is shut down at the end.

        feeder = threading.Thread(target=feed)
        feeder.start()
        while not stop.is_set():
            received.value += len(c.sock.recv(1 << 20))
        c.sock.shutdown(socket.SHUT_RDWR)
        feeder.join()


class FairnessTest(ServerTestCase):
    def test_greedy_pipelines_do_not_starve_other_clients(self):
        self.start()
        polite = self.client()
        polite.call("SET", "medium", b"x" * 100_000)

        # Separate processes: as threads they would compete with the measuring
        # thread for the interpreter lock, which would dominate the latencies.
        context = multiprocessing.get_context("fork")
        stop = context.Event()
        received = [context.Value("q", 0) for _ in range(4)]
        greedy = [context.Process(target=greedy_client, args=(self.port, stop, r))
                  for r in received]
        for process in greedy:
            process.start()
        latencies = []
        try:
            self.eventually(lambda: all(r.value > 0 for r in received), "no load")
            deadline = time.monotonic() + 2
            while time.monotonic() < deadline:
                start = time.monotonic()
                self.assertEqual(polite.call("PING"), "PONG")
                latencies.append(time.monotonic() - start)
        finally:
            stop.set()
            for process in greedy:
                process.join(10)
                process.kill()

        latencies.sort()
        print(f"{len(latencies)} pings, median {latencies[len(latencies) // 2] * 1e3:.1f} ms, "
              f"max {latencies[-1] * 1e3:.1f} ms; greedy MB: "
              f"{[r.value // 10**6 for r in received]}", file=sys.stderr)
        self.assertGreater(min(r.value for r in received), 10_000_000, "a greedy client starved")
        self.assertGreater(len(latencies), 20)
        self.assertLess(latencies[-1], 0.5)


class FuzzTest(ServerTestCase):
    def test_corrupted_and_fragmented_streams(self):
        self.start()

        def fuzz(n):
            rng = random.Random(n)
            for _ in range(60):
                wire = bytearray(b"".join(
                    encode(rng.choice(["SET", "GET", "DEL", "ECHO"]), f"fuzz:{rng.randrange(9)}",
                           *[rng.randbytes(rng.randrange(20)) for _ in range(rng.randrange(3))])
                    for _ in range(rng.randrange(1, 20))))
                for _ in range(rng.randrange(4)):
                    position = rng.randrange(len(wire))
                    action = rng.randrange(3)
                    if action == 0:
                        wire[position] = rng.randrange(256)
                    elif action == 1:
                        del wire[position:position + rng.randrange(1, 10)]
                    else:
                        wire[position:position] = rng.choice([b"\r\n", b"*", b"$-1\r\n", b"\0",
                                                              b"*3\r\n", b"$99999999999\r\n"])
                    if not wire:
                        break
                with Client(self.port) as c:
                    try:
                        while wire:
                            size = rng.randrange(1, 60)
                            c.send(wire[:size])
                            del wire[:size]
                        c.sock.shutdown(socket.SHUT_WR)
                        while True:  # Every reply must be well formed.
                            try:
                                c.reply()
                            except ReplyError:
                                pass
                    except (EOFError, ConnectionError, OSError) as e:
                        self.assertNotIsInstance(e, TimeoutError, "server went silent")

        run_threads(8, fuzz)
        c = self.client()
        self.assertEqual(c.call("SET", "after", "fuzz"), "OK")
        self.assertEqual(c.call("GET", "after"), b"fuzz")


if __name__ == "__main__":
    unittest.main()
