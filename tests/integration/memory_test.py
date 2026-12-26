"""The memory limit and eviction as clients see them."""

import random
import threading
import time
import unittest

from harness import Client, ReplyError, ServerTestCase, encode

MB = 1024 * 1024


class MemoryTest(ServerTestCase):
    @staticmethod
    def info(client):
        lines = client.call("INFO").decode().split("\r\n")
        return {k: int(v) if v.isdigit() else v
                for k, v in (line.split(":", 1) for line in lines if ":" in line)}

    def test_least_recently_used_keys_are_evicted(self):
        self.start("--max-memory", "1mb")
        c = self.client()
        value = b"x" * 100_000
        for i in range(10):
            c.call("SET", i, value)
        self.assertEqual(self.info(c)["evicted_keys"], 0)
        c.call("GET", 0)
        c.call("SET", 10, value)
        self.assertIsNone(c.call("GET", 1))
        self.assertEqual(c.call("GET", 0), value)
        info = self.info(c)
        self.assertEqual((info["evicted_keys"], info["maxmemory"]), (1, MB))
        self.assertLessEqual(info["used_memory_dataset"], MB)

    def test_oversized_value_is_rejected_and_harmless(self):
        self.start("--max-memory", "1MB")
        c = self.client()
        c.call("SET", "k", "v")
        for key in ("k", "other"):
            with self.assertRaisesRegex(ReplyError, "^OOM "):
                c.call("SET", key, b"x" * MB)
        self.assertEqual(c.call("GET", "k"), b"v")
        info = self.info(c)
        self.assertEqual((info["evicted_keys"], info["rejected_writes"]), (0, 2))

    def test_process_memory_stays_bounded_under_constant_writes(self):
        process = self.start("--max-memory", "20mb")
        c = self.client()
        rng = random.Random(8)
        for start in range(0, 100_000, 1000):  # About 200 MB in total.
            c.send(b"".join(encode("SET", start + i, b"x" * rng.randrange(4000))
                            for i in range(1000)))
            for _ in range(1000):
                self.assertEqual(c.reply(), "OK")
        info = self.info(c)
        self.assertGreater(info["evicted_keys"], 50_000)
        self.assertGreater(info["used_memory_dataset"], 19 * MB)
        self.assertLessEqual(info["used_memory_dataset"], 20 * MB)
        self.assertGreater(info["used_memory_rss"], info["used_memory_dataset"])
        if not self.is_sanitized(process):  # Sanitizers hold on to freed memory.
            self.assertLess(self.rss_kb(process), 60 * 1024)

    def test_concurrent_clients_under_memory_pressure(self):
        self.start("--max-memory", "2mb")
        failures = []

        def work(n):
            rng = random.Random(n)
            try:
                with Client(self.port) as c:
                    for step in range(1500):
                        key = f"k{rng.randrange(400)}"
                        action = rng.randrange(10)
                        if action < 5:
                            # Self-describing, so any mix-up of values is visible.
                            value = (key + ":").encode() * rng.randrange(1, 4000)
                            options = ("PX", rng.randrange(1, 200)) if action == 0 else ()
                            assert c.call("SET", key, value, *options) == "OK"
                        elif action < 9:
                            value = c.call("GET", key)
                            unit = (key + ":").encode()
                            assert value is None or value == unit * (len(value) // len(unit)), key
                        else:
                            assert c.call("DEL", key) in (0, 1)
                        if step % 100 == 0:
                            info = self.info(c)
                            assert info["used_memory_dataset"] <= 2 * MB, info
            except BaseException as e:
                failures.append(e)

        threads = [threading.Thread(target=work, args=(n,)) for n in range(10)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(failures, [])
        c = self.client()
        info = self.info(c)
        self.assertGreater(info["evicted_keys"], 100)
        self.assertGreater(info["expired_keys"], 0)
        # With every key gone, nothing may remain on the books.
        c.call("DEL", *[f"k{i}" for i in range(400)])
        time.sleep(0.3)
        self.assertEqual(self.info(c)["used_memory_dataset"], 0)


if __name__ == "__main__":
    unittest.main()
