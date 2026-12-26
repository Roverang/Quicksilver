"""The write-ahead log as clients and operators see it."""

import os
import resource
import shutil
import struct
import subprocess
import tempfile
import time
import unittest

from harness import BINARY, ServerTestCase, encode, fault_environment


class PersistenceTest(ServerTestCase):
    def setUp(self):
        self.directory = tempfile.mkdtemp(prefix="quicksilver-")
        self.addCleanup(shutil.rmtree, self.directory)
        self.wal = os.path.join(self.directory, "wal")
        self.synced_size_file = os.path.join(self.directory, "synced")

    def serve(self, *args, **popen_args):
        return self.start("--wal", self.wal, *args, **popen_args)

    def synced_size(self):
        with open(self.synced_size_file, "rb") as f:
            return struct.unpack("q", f.read(8))[0]

    def test_everything_survives_a_clean_restart(self):
        process = self.serve()
        c = self.client()
        blob = bytes(range(256))
        c.call("SET", blob, blob * 100)
        c.call("SET", "ttl", "v", "EX", 100)
        c.call("SET", "gone", "v")
        c.call("DEL", "gone")
        self.assertIn("recovered 0 keys", self.stop(process))
        process = self.serve()
        c = self.client()
        self.assertEqual(c.call("GET", blob), blob * 100)
        self.assertIn(c.call("TTL", "ttl"), range(90, 101))
        self.assertIsNone(c.call("GET", "gone"))
        self.assertIn("recovered 2 keys from 4 operations", self.stop(process))

    def test_acknowledged_writes_survive_sigkill_under_every_policy(self):
        for policy in ("always", "everysec", "never"):
            with self.subTest(policy=policy):
                process = self.serve("--wal-sync", policy)
                c = self.client()
                for i in range(200):
                    self.assertEqual(c.call("SET", f"{policy}:{i}", i), "OK")
                self.kill(process)
                process = self.serve()
                c = self.client()
                for i in range(200):
                    self.assertEqual(c.call("GET", f"{policy}:{i}"), str(i).encode())
                self.stop(process)

    def test_short_deadline_passes_during_downtime(self):
        process = self.serve()
        c = self.client()
        c.call("SET", "short", "v", "PX", 300)
        c.call("SET", "extended", "v", "PX", 300)
        c.call("EXPIRE", "extended", 100)
        self.kill(process)
        time.sleep(0.35)
        self.serve()
        c = self.client()
        self.assertIsNone(c.call("GET", "short"))
        self.assertEqual(c.call("GET", "extended"), b"v")

    def test_no_reply_is_sent_before_the_sync(self):
        self.serve(env=fault_environment(sync_delay_ms=300))
        writer, reader = self.client(), self.client()
        reader.call("PING")
        start = time.monotonic()
        writer.send(encode("SET", "k", "v"))
        time.sleep(0.05)
        # A reader must not see a value that could still be lost, either.
        self.assertEqual(reader.call("GET", "k"), b"v")
        self.assertGreaterEqual(time.monotonic() - start, 0.29)
        self.assertEqual(writer.reply(), "OK")

    def test_one_sync_covers_many_operations(self):
        self.serve(env=fault_environment(sync_delay_ms=20))
        c = self.client()
        start = time.monotonic()
        c.send(b"".join(encode("SET", i, "v") for i in range(2000)))
        for _ in range(2000):
            self.assertEqual(c.reply(), "OK")
        self.assertLess(time.monotonic() - start, 5)  # Separately: 40 seconds.

    def test_failed_sync_is_never_acknowledged(self):
        # Sync 1 happens at startup, and 2 and 3 are for the first two commands.
        process = self.serve(env=fault_environment(fail_sync=4))
        process.expected_exit = 1
        writer, bystander = self.client(), self.client()
        self.assertEqual(writer.call("SET", "a", "1"), "OK")
        self.assertEqual(writer.call("SET", "b", "2"), "OK")
        self.assertEqual(bystander.call("PING"), "PONG")
        with self.assertRaises((EOFError, ConnectionError)):
            writer.call("SET", "c", "3")
        with self.assertRaises((EOFError, ConnectionError)):
            bystander.call("GET", "c")
        self.assertIn("cannot sync write-ahead log", self.stop(process))
        self.serve()
        c = self.client()
        self.assertEqual((c.call("GET", "a"), c.call("GET", "b")), (b"1", b"2"))

    def test_full_disk_is_never_acknowledged(self):
        # A real partial write: the kernel writes up to the limit, then fails.
        process = self.serve(preexec_fn=lambda: resource.setrlimit(
            resource.RLIMIT_FSIZE, (10_000, 10_000)))
        process.expected_exit = 1
        c = self.client()
        acknowledged = 0
        with self.assertRaises((EOFError, ConnectionError)):
            while True:
                self.assertEqual(c.call("SET", acknowledged, b"x" * 700), "OK")
                acknowledged += 1
        self.assertGreater(acknowledged, 5)
        self.assertIn("File too large", self.stop(process))
        process = self.serve()
        c = self.client()
        for i in range(acknowledged):
            self.assertEqual(c.call("GET", i), b"x" * 700)
        self.assertIsNone(c.call("GET", acknowledged))
        self.assertNotIn("incomplete", self.stop(process))  # It was cut off at once.

    def test_corruption_stops_the_server_until_repaired(self):
        process = self.serve()
        c = self.client()
        for i in range(10):
            c.call("SET", i, "value")
        self.stop(process)
        with open(self.wal, "r+b") as f:
            f.seek(-100, os.SEEK_END)
            f.write(b"!")
        with open(self.wal, "rb") as f:
            damaged = f.read()
        result = subprocess.run([BINARY, "--port", "0", "--wal", self.wal], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertIn("is corrupted at byte", result.stderr)
        with open(self.wal, "rb") as f:
            self.assertEqual(f.read(), damaged)

        process = self.serve("--wal-repair")
        c = self.client()
        present = [c.call("GET", i) is not None for i in range(10)]
        self.assertEqual(present, sorted(present, reverse=True))  # A prefix survives.
        self.assertTrue(present[0])
        self.assertFalse(present[9])
        self.assertIn("moved", self.stop(process))
        self.stop(self.serve())

    def test_log_cannot_be_shared(self):
        self.serve()
        result = subprocess.run([BINARY, "--port", "0", "--wal", self.wal], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertIn("in use by another process", result.stderr)

    def test_everysec_syncs_an_idle_server(self):
        process = self.serve("--wal-sync", "everysec",
                             env=fault_environment(synced_size_file=self.synced_size_file))
        c = self.client()
        c.call("SET", "k", "1")
        c.call("SET", "k", "2")
        self.eventually(lambda: self.synced_size() == os.path.getsize(self.wal),
                        "not synced", timeout=3)
        before = self.cpu_seconds(process)
        time.sleep(0.5)
        self.assertLess(self.cpu_seconds(process) - before, 0.1)

    def test_clean_shutdown_syncs_whatever_the_policy(self):
        process = self.serve("--wal-sync", "never",
                             env=fault_environment(synced_size_file=self.synced_size_file))
        self.client().call("SET", "k", "v")
        self.assertLess(self.synced_size(), os.path.getsize(self.wal))
        self.stop(process)
        self.assertEqual(self.synced_size(), os.path.getsize(self.wal))


if __name__ == "__main__":
    unittest.main()
