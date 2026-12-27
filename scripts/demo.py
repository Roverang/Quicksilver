#!/usr/bin/env python3
"""A guided demonstration against the real server.

    scripts/demo.py [--pause SECONDS] [SERVER_BINARY]

Every reply shown comes from the server and is compared with the expected one, so the
demonstration fails instead of showing something wrong. It uses a free port and a
temporary directory, and needs only Python 3 and a built server.
"""

import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                "..", "tests", "integration"))

DEFAULT_BINARY = os.environ.get("QUICKSILVER_BIN") or os.path.expanduser(
    "~/build/quicksilver/release/quicksilver")
REASONS = {0: "DEL", 1: "expired", 2: "evicted"}
PHOTO = b"x" * 300_000


def show(value):
    if value is None:
        return "(nil)"
    if isinstance(value, int):
        return f"(integer) {value}"
    if isinstance(value, bytes):
        return f"({len(value)} bytes)" if len(value) > 100 else f'"{value.decode()}"'
    return value


class Demo:
    def __init__(self, binary, pause, directory):
        self.binary = binary
        self.pause = pause
        self.wal = os.path.join(directory, "demo.wal")
        self.process = self.client = None

    def say(self, text=""):
        print(text, flush=True)

    def title(self, text):
        time.sleep(self.pause)
        self.say(f"\n== {text}")

    def check(self, what, actual, expected):
        if actual != expected:
            sys.exit(f"demo failed: {what}: expected {expected!r}, got {actual!r}")

    def start(self):
        from harness import Client  # Needs QUICKSILVER_BIN, which main() sets.
        self.say("$ quicksilver --max-memory 1mb --wal demo.wal")
        self.process = subprocess.Popen(
            [self.binary, "--port", "0", "--max-memory", "1mb", "--wal", self.wal],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        recovery = self.process.stderr.readline()
        match = re.fullmatch(r"(recovered \d+ keys from \d+ operations) in \d+ ms\n", recovery)
        ready = re.search(r":(\d+)\n$", self.process.stdout.readline())
        if not match or not ready:
            sys.exit(f"demo failed: the server did not start: {recovery}")
        self.say(match.group(1))  # Without the duration, so that the output is reproducible.
        self.client = Client(int(ready.group(1)))
        return match.group(1)

    def call(self, *args, expect, pause=True):
        words = [show(a) if isinstance(a, bytes) else f'"{a}"' if " " in str(a) else str(a)
                 for a in args]
        reply = self.client.call(*args)
        self.say(f"> {' '.join(words)}\n{show(reply)}")
        self.check(" ".join(words), reply, expect)
        if pause:
            time.sleep(self.pause / 4)

    def info(self, field):
        text = self.client.call("INFO").decode()
        return int(re.search(rf"^{field}:(\d+)", text, re.MULTILINE).group(1))

    def log(self):
        from wal_reader import read_operations
        with open(self.wal, "rb") as f:
            operations = read_operations(f.read())
        lines = []
        for number, changes in enumerate(operations, 1):
            texts = []
            for kind, key, *rest in changes:
                note = {"set": lambda: show(rest[0]), "erase": lambda: f"({REASONS[rest[0]]})",
                        "expire": lambda: "(deadline)"}[kind]()
                texts.append(f"{kind} {key.decode()} {note}")
            lines.append(f"{number}: {' + '.join(texts)}")
        return lines

    def run(self):
        self.title("Start with a 1 MB limit and a write-ahead log")
        self.start()

        self.title("SET and GET")
        self.call("SET", "greeting", "hello world", expect="OK")
        self.call("GET", "greeting", expect=b"hello world")

        self.title("TTL expiration")
        self.call("SET", "session", "abc123", "EX", 1, expect="OK",
                  pause=False)  # The time to live is running.
        self.call("TTL", "session", expect=1)
        self.say("(wait 1.2 seconds)")
        time.sleep(1.2)
        self.call("GET", "session", expect=None)
        self.call("TTL", "session", expect=-2)

        self.title("LRU eviction: three photos fit into 1 MB, a fourth does not")
        for i in (1, 2, 3):
            self.call("SET", f"photo:{i}", PHOTO, expect="OK")
        self.say("(read greeting and photo:1, which leaves photo:2 as least recently used)")
        self.call("GET", "greeting", expect=b"hello world")
        self.call("GET", "photo:1", expect=PHOTO)
        self.call("SET", "photo:4", PHOTO, expect="OK")
        self.call("GET", "photo:2", expect=None)
        self.call("GET", "photo:1", expect=PHOTO)
        evicted = self.info("evicted_keys")
        self.say(f"evicted_keys: {evicted}")
        self.check("evicted_keys", evicted, 1)

        self.title("Write-ahead log, decoded by an independent reader")
        self.call("SET", "durable", "yes", expect="OK")
        lines = self.log()
        self.say("\n".join(lines))
        self.check("log", lines, [
            '1: set greeting "hello world"',
            '2: set session "abc123"',
            "3: erase session (expired)",
            "4: set photo:1 (300000 bytes)",
            "5: set photo:2 (300000 bytes)",
            "6: set photo:3 (300000 bytes)",
            "7: erase photo:2 (evicted) + set photo:4 (300000 bytes)",
            '8: set durable "yes"'])

        self.title("Forced termination: no chance to save anything")
        self.say("$ kill -9 <server>")
        self.process.kill()
        self.process.communicate()
        self.check("exit status", self.process.returncode, -signal.SIGKILL)
        self.say("server killed")

        self.title("Restart and recovery")
        self.check("recovery", self.start(), "recovered 5 keys from 8 operations")
        self.call("GET", "durable", expect=b"yes")
        self.call("GET", "greeting", expect=b"hello world")
        self.call("GET", "photo:4", expect=PHOTO)
        self.say("(expired and evicted keys stay gone)")
        self.call("GET", "session", expect=None)
        self.call("GET", "photo:2", expect=None)

        self.process.send_signal(signal.SIGTERM)
        _, stderr = self.process.communicate(timeout=10)
        self.check(f"clean shutdown {stderr}", self.process.returncode, 0)
        self.say("\nAll replies were as expected.")


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("binary", nargs="?", default=DEFAULT_BINARY,
                        help="server to run (default: $QUICKSILVER_BIN or the release build)")
    parser.add_argument("--pause", type=float, default=0, metavar="SECONDS",
                        help="wait between steps, for presenting or recording")
    options = parser.parse_args()
    if not os.access(options.binary, os.X_OK):
        sys.exit(f"{options.binary} not found; build it with scripts/check.sh release")
    os.environ["QUICKSILVER_BIN"] = options.binary

    directory = tempfile.mkdtemp(prefix="quicksilver-demo-")
    demo = Demo(options.binary, options.pause, directory)
    try:
        demo.run()
    finally:
        if demo.process is not None and demo.process.poll() is None:
            demo.process.kill()
            demo.process.wait()
        shutil.rmtree(directory)


if __name__ == "__main__":
    main()
