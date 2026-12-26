"""Checks that the benchmark load generator sends and counts what it claims to."""

import json
import os
import re
import subprocess
import unittest

from harness import ServerTestCase


class LoadGeneratorTest(ServerTestCase):
    def load(self, **options):
        command = [os.environ["LOADGEN_BIN"], "--port", str(self.port)]
        for name, value in options.items():
            command += ["--" + name.replace("_", "-"), str(value)]
        run = subprocess.run(command, capture_output=True, text=True, timeout=30)
        self.assertEqual(run.returncode, 0, run.stderr)
        return json.loads(run.stdout)

    def info(self, field):
        return int(re.search(field + r"=(\d+)", self.client().call("INFO").decode()).group(1))

    def test_requests_are_sent_and_counted(self):
        self.start()
        # Uneven shares per thread, connection and batch.
        result = self.load(requests=1003, clients=7, threads=3, pipeline=10, sequential=1)
        self.assertEqual((result["requests"], result["errors"]), (1003, 0))
        self.assertEqual(self.info("db0:keys"), 1003)
        self.assertEqual(self.client().call("GET", "key:%012d" % 1002), b"x" * 100)

        result = self.load(requests=5000, clients=20, get_percent=100, keys=1003)
        self.assertEqual((result["requests"], result["misses"]), (5000, 0))
        result = self.load(requests=5000, clients=20, get_percent=100, keys=2006)
        self.assertAlmostEqual(result["misses"] / 5000, 0.5, delta=0.05)

    def test_mix_and_large_values(self):
        self.start()
        self.load(requests=100, value_size=100_000, sequential=1, pipeline=20, clients=2)
        result = self.load(requests=1000, value_size=100_000, keys=100, get_percent=50, pipeline=5)
        self.assertEqual((result["requests"], result["errors"], result["misses"]), (1000, 0, 0))
        self.assertLessEqual(result["p50_us"], result["p99_us"])
        self.assertLessEqual(result["p99_us"], result["max_us"])

    def test_error_replies_are_counted(self):
        self.start("--max-memory", "10kb")
        result = self.load(requests=500, value_size=20_000)
        self.assertEqual(result["errors"], 500)


if __name__ == "__main__":
    unittest.main()
