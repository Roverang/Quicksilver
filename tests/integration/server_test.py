"""Black-box tests: start the real server binary and talk to it over TCP.

QUICKSILVER_BIN must name the server binary. REDIS_CLI may name a redis-cli
binary; otherwise PATH is searched and RedisCliTest is skipped if none exists.
"""

import os
import random
import re
import resource
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import unittest

BINARY = os.environ["QUICKSILVER_BIN"]
REDIS_CLI = os.environ.get("REDIS_CLI") or shutil.which("redis-cli")
SKIPPED = 77  # Matches SKIP_RETURN_CODE in tests/CMakeLists.txt.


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
            raise ReplyError(rest.decode())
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

    def client(self):
        client = Client(self.port)
        self.addCleanup(client.__exit__)
        return client


class ProtocolTest(ServerTestCase):
    def setUp(self):
        self.start()

    def test_basic_commands(self):
        c = self.client()
        self.assertEqual(c.call("PING"), "PONG")
        self.assertEqual(c.call("ECHO", "hello"), b"hello")
        self.assertIsNone(c.call("GET", "k"))
        self.assertEqual(c.call("SET", "k", "v"), "OK")
        self.assertEqual(c.call("GET", "k"), b"v")
        self.assertEqual(c.call("DEL", "k", "nope"), 1)
        with self.assertRaisesRegex(ReplyError, "unknown command"):
            c.call("NOPE")
        self.assertEqual(c.call("PING"), "PONG")  # Command errors are not fatal.

    def test_binary_values(self):
        c = self.client()
        blob = bytes(range(256)) * 10
        self.assertEqual(c.call("SET", blob, blob[::-1]), "OK")
        self.assertEqual(c.call("GET", blob), blob[::-1])

    def test_request_sent_one_byte_per_segment(self):
        c = self.client()
        for byte in encode("SET", "slow", "a\r\nb"):
            c.send(bytes([byte]))
            time.sleep(0.001)
        self.assertEqual(c.reply(), "OK")
        self.assertEqual(c.call("GET", "slow"), b"a\r\nb")

    def test_randomly_fragmented_pipeline(self):
        rng = random.Random(7)
        c = self.client()
        values = [rng.randbytes(rng.randrange(200)) for _ in range(500)]
        wire = b"".join(encode("SET", f"k{i}", v) + encode("GET", f"k{i}")
                        for i, v in enumerate(values))
        while wire:
            n = rng.randrange(1, 2000)
            c.send(wire[:n])
            wire = wire[n:]
        for value in values:
            self.assertEqual(c.reply(), "OK")
            self.assertEqual(c.reply(), value)

    def test_largest_allowed_value_round_trips(self):
        c = self.client()
        value = random.Random(1).randbytes(16 * 1024 * 1024)
        self.assertEqual(c.call("SET", "big", value), "OK")
        self.assertTrue(c.call("GET", "big") == value)

    def test_malformed_and_oversized_requests(self):
        cases = {
            b"GET / HTTP/1.1\r\n": "expected '\\*', got 'G'",
            b"*abc\r\n": "invalid multibulk length",
            b"*1000000\r\n": "invalid multibulk length",
            b"*1\r\n$16777217\r\n": "invalid bulk length",
            b"*1\r\n$-5\r\n": "invalid bulk length",
            b"*1\r\n+PING\r\n": "expected '\\$', got '\\+'",
            b"*1\r\n$4\r\nPINGxx": "not terminated by CRLF",
        }
        for wire, message in cases.items():
            with self.subTest(wire=wire), Client(self.port) as c:
                c.send(wire)
                with self.assertRaisesRegex(ReplyError, "ERR Protocol error: .*" + message):
                    c.reply()
                with self.assertRaises(EOFError):
                    c.reply()
        self.assertEqual(self.client().call("PING"), "PONG")

    def test_half_closed_client_still_gets_replies(self):
        c = self.client()
        c.send(encode("PING") * 3)
        c.sock.shutdown(socket.SHUT_WR)
        self.assertEqual([c.reply() for _ in range(3)], ["PONG"] * 3)
        with self.assertRaises(EOFError):
            c.reply()


class StorageTest(ServerTestCase):
    def test_large_dataset_through_growth_and_shrinking(self):
        self.start()
        c = self.client()
        count, batch = 100_000, 1000

        def pipeline(command, expected):
            for start in range(0, count, batch):
                ids = range(start, start + batch)
                c.send(b"".join(encode(*command(i)) for i in ids))
                self.assertEqual([c.reply() for _ in ids], [expected(i) for i in ids])

        pipeline(lambda i: ("SET", f"key:{i}", i), lambda i: "OK")
        pipeline(lambda i: ("GET", f"key:{i}"), lambda i: str(i).encode())
        pipeline(lambda i: ("SET", f"key:{i}", -i), lambda i: "OK")
        pipeline(lambda i: ("DEL", f"key:{i}") if i % 10 else ("PING",),
                 lambda i: 1 if i % 10 else "PONG")
        pipeline(lambda i: ("GET", f"key:{i}"), lambda i: None if i % 10 else str(-i).encode())


class ConcurrencyTest(ServerTestCase):
    def test_interleaved_clients(self):
        self.start()
        errors = []

        def worker(n):
            try:
                with Client(self.port) as c:
                    for i in range(100):
                        assert c.call("SET", f"{n}:{i}", f"{n}-{i}") == "OK"
                        assert c.call("GET", f"{n}:{i}") == f"{n}-{i}".encode()
            except Exception as e:  # Reported by the main thread.
                errors.append(repr(e))

        threads = [threading.Thread(target=worker, args=(n,)) for n in range(20)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        self.assertEqual(errors, [])

    def test_incomplete_request_does_not_block_others(self):
        self.start()
        stalled = self.client()
        stalled.send(encode("SET", "k", "v")[:-3])
        self.assertEqual(self.client().call("PING"), "PONG")
        stalled.send(encode("SET", "k", "v")[-3:])
        self.assertEqual(stalled.reply(), "OK")

    def test_client_that_never_reads_has_bounded_cost(self):
        process = self.start()
        greedy = self.client()
        self.assertEqual(greedy.call("SET", "big", b"x" * 1_000_000), "OK")

        def flood():
            try:
                greedy.send(encode("GET", "big") * 20_000)  # 20 GB of replies.
            except OSError:
                pass  # Expected once the socket is shut down below.

        flooder = threading.Thread(target=flood)
        flooder.start()
        other = self.client()
        deadline = time.monotonic() + 1
        while time.monotonic() < deadline:
            self.assertEqual(other.call("PING"), "PONG")
        with open(f"/proc/{process.pid}/status") as status:
            rss_kb = int(re.search(r"VmRSS:\s+(\d+)", status.read()).group(1))
        greedy.sock.shutdown(socket.SHUT_RDWR)
        flooder.join()
        self.assertLess(rss_kb, 200_000)

    def test_abrupt_disconnects(self):
        self.start()
        linger_rst = b"\x01\x00\x00\x00\x00\x00\x00\x00"  # close() sends RST.
        for i in range(200):
            c = Client(self.port)
            c.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, linger_rst)
            c.send(encode("PING") * (i % 5) + b"*2\r\n$3"[:i % 8])
            c.__exit__()
        self.assertEqual(self.client().call("PING"), "PONG")

    def test_max_clients(self):
        self.start("--max-clients", "2")
        first, second = self.client(), self.client()
        first.call("PING"), second.call("PING")
        with self.assertRaisesRegex(ReplyError, "max number of clients"):
            self.client().reply()
        first.__exit__()
        for _ in range(100):  # The slot frees once the server sees the close.
            try:
                self.assertEqual(self.client().call("PING"), "PONG")
                return
            except (ReplyError, OSError, EOFError):
                time.sleep(0.02)
        self.fail("slot was not released")

    def test_recovers_from_file_descriptor_exhaustion(self):
        process = self.start(
            preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_NOFILE, (12, 12)))
        clients = [self.client() for _ in range(20)]  # Excess waits in the backlog.
        self.assertEqual(clients[0].call("PING"), "PONG")
        before = self.cpu_seconds(process)
        time.sleep(1)
        self.assertLess(self.cpu_seconds(process) - before, 0.3, "server is spinning")
        for c in clients[:15]:
            c.__exit__()
        self.assertEqual(clients[-1].call("PING"), "PONG")


class LifecycleTest(ServerTestCase):
    def test_signals_stop_cleanly_with_clients_connected(self):
        for sig in (signal.SIGTERM, signal.SIGINT):
            with self.subTest(sig=sig):
                process = self.start()
                c = self.client()
                c.call("PING")
                process.send_signal(sig)
                self.assertEqual(process.wait(timeout=5), 0)
                with self.assertRaises(EOFError):
                    c.reply()

    def test_shutdown_delivers_pending_reply(self):
        process = self.start()
        c = self.client()
        value = b"x" * 16_000_000  # Larger than the kernel will buffer.
        c.call("SET", "big", value)
        c.send(encode("GET", "big"))
        self.assertEqual(c.sock.recv(1, socket.MSG_PEEK), b"$")
        process.send_signal(signal.SIGTERM)
        time.sleep(0.1)
        self.assertTrue(c.reply() == value)
        self.assertEqual(process.wait(timeout=5), 0)

    def test_shutdown_does_not_wait_forever_for_slow_reader(self):
        process = self.start()
        c = self.client()
        c.call("SET", "big", b"x" * 16_000_000)
        c.send(encode("GET", "big"))
        c.sock.recv(1, socket.MSG_PEEK)
        process.send_signal(signal.SIGTERM)
        self.assertEqual(process.wait(timeout=8), 0)

    def test_port_in_use(self):
        self.start()
        result = subprocess.run([BINARY, "--port", str(self.port)], capture_output=True,
                                text=True, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Address already in use", result.stderr)

    def test_invalid_arguments(self):
        for args in (["--port", "65536"], ["--port", "12x"], ["--port"], ["--max-clients", "0"],
                     ["--bogus"]):
            with self.subTest(args=args):
                result = subprocess.run([BINARY, *args], capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 2)

    def test_binds_only_to_loopback_by_default(self):
        self.start()
        with open("/proc/net/tcp") as table:
            listeners = [line.split()[1] for line in table if line.split()[3] == "0A"]
        self.assertIn(f"0100007F:{self.port:04X}", listeners)


@unittest.skipUnless(REDIS_CLI, "redis-cli not found")
class RedisCliTest(ServerTestCase):
    def cli(self, *args, stdin=None):
        result = subprocess.run([REDIS_CLI, "-p", str(self.port), *args], input=stdin,
                                stdin=subprocess.DEVNULL if stdin is None else None,
                                capture_output=True, timeout=10)
        return (result.stdout + result.stderr).decode().strip()

    def test_commands(self):
        self.start()
        self.assertEqual(self.cli("PING"), "PONG")
        self.assertEqual(self.cli("ECHO", "hello world"), "hello world")
        self.assertEqual(self.cli("SET", "k", "v 1"), "OK")
        self.assertEqual(self.cli("GET", "k"), "v 1")
        self.assertEqual(self.cli("--no-raw", "DEL", "k", "x"), "(integer) 1")
        self.assertEqual(self.cli("--no-raw", "GET", "k"), "(nil)")
        self.assertIn("ERR unknown command 'NOPE'", self.cli("NOPE"))

    def test_value_from_stdin_and_script(self):
        self.start()
        self.assertEqual(self.cli("-x", "SET", "k", stdin=b"a\nb"), "OK")
        self.assertEqual(self.cli("GET", "k"), "a\nb")
        self.assertEqual(self.cli(stdin=b"SET s 1\nGET s\nDEL s\n").split(), ["OK", "1", "1"])


if __name__ == "__main__":
    if sys.argv[1:2] == ["RedisCliTest"] and not REDIS_CLI:
        print("redis-cli not found; skipping")
        sys.exit(SKIPPED)
    unittest.main()
