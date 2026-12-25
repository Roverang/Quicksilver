"""Key expiration as clients see it, including reclaiming without any access."""

import os
import random
import threading
import time
import unittest

from harness import Client, ServerTestCase, encode


class ExpirationTest(ServerTestCase):
    def test_keys_vanish_on_time(self):
        self.start()
        c = self.client()
        for ttl_ms in (50, 200, 400):
            before_set = time.monotonic()
            c.call("SET", "k", "v", "PX", ttl_ms)
            after_set = time.monotonic()
            while True:
                sent = time.monotonic()
                value = c.call("GET", "k")
                received = time.monotonic()
                # The deadline lies ttl_ms after some moment between before_set
                # and after_set. The server's clock counts whole milliseconds.
                if value is None:
                    self.assertGreaterEqual(received - before_set, (ttl_ms - 1) / 1000)
                    break
                self.assertLess(sent - after_set, ttl_ms / 1000, "expired key was returned")
                time.sleep(0.002)

    def test_expire_and_ttl(self):
        self.start()
        c = self.client()
        self.assertEqual(c.call("TTL", "k"), -2)
        c.call("SET", "k", "v")
        self.assertEqual(c.call("TTL", "k"), -1)
        self.assertEqual(c.call("EXPIRE", "k", 1), 1)
        self.assertIn(c.call("TTL", "k"), (0, 1))  # 0 if this took over half a second.
        c.call("SET", "kept", "v", "PX", 300)
        c.call("SET", "kept", "v")
        time.sleep(1.05)
        self.assertEqual(c.call("TTL", "k"), -2)
        self.assertEqual(c.call("GET", "kept"), b"v")

    def test_memory_is_reclaimed_without_access(self):
        # AddressSanitizer keeps up to 256 MB of freed memory by default, which
        # would hide the effect. Other builds ignore the variable.
        process = self.start(env={**os.environ, "ASAN_OPTIONS": "quarantine_size_mb=1"})
        c = self.client()
        for i in range(100):
            c.call("SET", i, b"x" * 1_000_000)
        self.assertGreater(self.rss_kb(process), 90_000)
        for i in range(100):
            self.assertEqual(c.call("EXPIRE", i, 1), 1)
        self.eventually(lambda: self.rss_kb(process) < 40_000, "expired keys were not reclaimed")

    def test_waiting_for_deadlines_costs_no_cpu(self):
        process = self.start()
        c = self.client()
        c.call("SET", "soon", "v", "PX", 700)
        c.call("SET", "far", "v", "EX", 10**12)  # Far beyond epoll's timeout range.
        before = self.cpu_seconds(process)
        time.sleep(1)
        self.assertLess(self.cpu_seconds(process) - before, 0.1)
        self.assertGreater(c.call("TTL", "far"), 10**11)

    def test_clients_are_served_during_mass_expiration(self):
        process = self.start()
        ttl = 1.5
        batches, batch_size = 150, 1000
        expired_after = []  # Per batch, when all of its keys must be gone.
        done = threading.Event()
        failures = []

        def load():
            try:
                with Client(self.port) as c:
                    for b in range(batches):
                        c.send(b"".join(encode("SET", f"{b}:{i}", "v", "PX", int(ttl * 1000))
                                        for i in range(batch_size)))
                        for _ in range(batch_size):
                            assert c.reply() == "OK"
                        expired_after.append(time.monotonic() + ttl)
            except BaseException as e:
                failures.append(e)

        def read():
            rng = random.Random(5)
            checked = 0
            try:
                with Client(self.port) as c:
                    while not done.is_set():
                        now = time.monotonic()
                        due = [b for b, t in enumerate(list(expired_after)) if t < now]
                        if not due:
                            time.sleep(0.01)
                            continue
                        # Prefer the newest: most likely not reclaimed yet.
                        key = f"{due[-1]}:{rng.randrange(batch_size)}"
                        assert c.call("GET", key) is None, "expired key was returned"
                        checked += 1
                assert checked > 100, checked
            except BaseException as e:
                failures.append(e)

        loader, reader = threading.Thread(target=load), threading.Thread(target=read)
        loader.start()
        reader.start()
        c = self.client()
        c.call("SET", "persistent", "v")
        slowest = 0
        while loader.is_alive() or time.monotonic() < expired_after[-1] + 0.5:
            start = time.monotonic()
            self.assertEqual(c.call("GET", "persistent"), b"v")
            slowest = max(slowest, time.monotonic() - start)
        done.set()
        loader.join()
        reader.join()
        self.assertEqual(failures, [])
        self.assertLess(slowest, 0.5)
        before = self.cpu_seconds(process)
        time.sleep(0.5)
        self.assertLess(self.cpu_seconds(process) - before, 0.1, "still busy after expiration")


if __name__ == "__main__":
    unittest.main()
