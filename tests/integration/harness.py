"""Shared by the integration tests: a RESP client and a server fixture.

QUICKSILVER_BIN must name the server binary.
"""

import os
import re
import signal
import socket
import subprocess
import time
import unittest

BINARY = os.environ["QUICKSILVER_BIN"]


def encode(*args):
    parts = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b"*%d\r\n" % len(parts) + b"".join(b"$%d\r\n%s\r\n" % (len(p), p) for p in parts)


class ReplyError(Exception):
    pass


class Client:
    """Minimal RESP2 client, independent of the server's own codec."""

    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.file = self.sock.makefile("rb")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.file.close()
        self.sock.close()

    def send(self, data):
        self.sock.sendall(data)

    def reply(self):
        line = self.file.readline()
        if not line.endswith(b"\r\n"):
            raise EOFError("connection closed")
        kind, rest = line[:1], line[1:-2]
        if kind == b"+":
            return rest.decode()
        if kind == b"-":
            raise ReplyError(rest.decode(errors="backslashreplace"))  # May echo raw input.
        if kind == b":":
            return int(rest)
        if kind == b"$":
            if rest == b"-1":
                return None
            body = self.file.read(int(rest) + 2)
            assert body[-2:] == b"\r\n", body[-2:]
            return body[:-2]
        raise AssertionError(f"unexpected reply {line!r}")

    def call(self, *args):
        self.send(encode(*args))
        return self.reply()


class ServerTestCase(unittest.TestCase):
    def start(self, *args, **popen_args):
        process = subprocess.Popen([BINARY, "--port", "0", *args], stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True, **popen_args)
        self.addCleanup(self.stop, process)
        match = re.fullmatch(r"quicksilver listening on .*:(\d+)\n", process.stdout.readline())
        self.assertIsNotNone(match, "server did not start")
        self.port = int(match.group(1))
        return process

    def stop(self, process):
        """Stops the server if needed. Any crash or sanitizer report fails the test."""
        if process.poll() is None:
            process.send_signal(signal.SIGTERM)
        try:
            _, stderr = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate()
            self.fail("server did not stop")
        self.assertEqual(process.returncode, 0, stderr)

    @staticmethod
    def cpu_seconds(process):
        with open(f"/proc/{process.pid}/stat") as stat:
            fields = stat.read().rsplit(")", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")

    @staticmethod
    def open_descriptors(process):
        return len(os.listdir(f"/proc/{process.pid}/fd"))

    @staticmethod
    def is_sanitized(process):
        with open(f"/proc/{process.pid}/maps") as maps:
            return "libasan" in maps.read()

    @staticmethod
    def rss_kb(process):
        with open(f"/proc/{process.pid}/status") as status:
            return int(re.search(r"VmRSS:\s+(\d+)", status.read()).group(1))

    def eventually(self, condition, message, timeout=10):
        deadline = time.monotonic() + timeout
        while not condition():
            if time.monotonic() > deadline:
                self.fail(message)
            time.sleep(0.02)

    def client(self):
        client = Client(self.port)
        self.addCleanup(client.__exit__)
        return client
