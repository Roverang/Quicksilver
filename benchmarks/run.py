#!/usr/bin/env python3
"""Runs the benchmarks and appends every single measurement to a JSON Lines file.

Every measured run gets a new server process with an empty data directory, is
preceded by a discarded warm-up, and is checked for errors and missing keys. Within
an experiment, one run of every combination is made before the next round starts, in
a new random order each time, so that slow changes of the machine's speed affect all
combinations alike.

Nothing is filtered: a failed run aborts the program, and all others are recorded.
"""

import argparse
import datetime
import fcntl
import json
import os
import platform
import random
import re
import shutil
import signal
import socket
import subprocess
import sys
import time

SERVER_CPUS = {0, 1, 2, 3}
SYNC_POLICIES = {"always": "always", "everysec": "everysec", "never": "no"}  # Ours: Redis's.


def encode(*args):
    parts = [a if isinstance(a, bytes) else str(a).encode() for a in args]
    return b"*%d\r\n" % len(parts) + b"".join(b"$%d\r\n%s\r\n" % (len(p), p) for p in parts)


class Server:
    """A Quicksilver or Redis process. `wal` is None, always, everysec or never."""

    def __init__(self, bench, kind, wal=None, max_memory=None, directory=None):
        self.kind, self.wal = kind, wal
        self.directory = directory or bench.new_directory()
        self.keep_directory = directory is not None
        self.log = os.path.join(self.directory, "wal")
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        if kind == "quicksilver":
            command = [bench.options.quicksilver, "--port", self.port, "--max-clients", 10000]
            if wal:
                command += ["--wal", self.log, "--wal-sync", wal]
            if max_memory:
                command += ["--max-memory", max_memory]
        else:
            command = [bench.options.redis, "--port", self.port, "--dir", self.directory,
                       "--save", "", "--maxclients", 10000, "--protected-mode", "no",
                       "--appendonly", "yes" if wal else "no",
                       "--appendfsync", SYNC_POLICIES[wal or "never"],
                       # Neither server compacts its log during a run.
                       "--auto-aof-rewrite-percentage", 0]
            if max_memory:
                command += ["--maxmemory", max_memory, "--maxmemory-policy", "allkeys-lru"]
        self.started = time.monotonic()
        self.process = subprocess.Popen(
            [str(c) for c in command], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
            text=True, preexec_fn=lambda: os.sched_setaffinity(0, SERVER_CPUS))
        self.wait_until_ready()

    def wait_until_ready(self):
        """Redis accepts connections while loading; Quicksilver only when done."""
        while True:
            if self.process.poll() is not None:
                raise RuntimeError(f"{self.kind} exited: {self.process.stderr.read()}")
            try:
                if not self.call("GET", "x").startswith(b"-"):
                    self.ready_after = time.monotonic() - self.started
                    return
            except ConnectionRefusedError:
                pass
            time.sleep(0.0005)

    def call(self, *args):
        """Returns the raw reply, which must be complete once it ends in a newline."""
        with socket.create_connection(("127.0.0.1", self.port), timeout=60) as s:
            s.sendall(encode(*args))
            reply = b""
            while True:
                reply += s.recv(65536)
                if reply.startswith(b"$") and not reply.startswith(b"$-1") and b"\r\n" in reply:
                    head, body = reply.split(b"\r\n", 1)
                    if len(body) == int(head[1:]) + 2:
                        return body[:-2]
                elif reply.endswith(b"\r\n"):
                    return reply

    def info(self):
        text = self.call("INFO").decode()
        return dict(line.split(":", 1) for line in text.split("\r\n") if ":" in line)

    def keys(self):
        return int(re.match(r"keys=(\d+)", self.info().get("db0", "keys=0")).group(1))

    def usage(self):
        """CPU time in ns, resident memory in bytes, and number of write calls."""
        base = f"/proc/{self.process.pid}"
        cpu = 0
        for task in os.listdir(f"{base}/task"):
            with open(f"{base}/task/{task}/schedstat") as f:
                cpu += int(f.read().split()[0])
        with open(f"{base}/status") as f:
            rss = int(re.search(r"VmRSS:\s+(\d+)", f.read()).group(1)) * 1024
        with open(f"{base}/io") as f:
            writes = int(re.search(r"syscw: (\d+)", f.read()).group(1))
        return cpu, rss, writes

    def stop(self, sig=signal.SIGTERM):
        self.process.send_signal(sig)
        self.process.communicate(timeout=60)
        if not self.keep_directory:
            shutil.rmtree(self.directory)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.stop()


class Bench:
    def __init__(self, options):
        self.options = options
        self.random = random.Random(options.seed)
        self.experiment = None
        self.data = os.path.join(options.data, f"bench-{os.getpid()}")
        self.counter = 0
        os.makedirs(self.data)
        os.makedirs(options.output, exist_ok=True)
        os.sched_setaffinity(0, os.sched_getaffinity(0) - SERVER_CPUS)  # Inherited by loadgen.

    def new_directory(self):
        self.counter += 1
        path = os.path.join(self.data, str(self.counter))
        os.makedirs(path)
        return path

    def servers(self, policies=(None, "always", "everysec", "never")):
        kinds = ["quicksilver"] + (["redis"] if self.options.redis else [])
        return [(kind, wal) for wal in policies for kind in kinds]

    def rounds(self, count, combinations):
        for number in range(self.options.rounds or count):
            self.probe_disk(number)  # Shows whether the machine was disturbed.
            order = list(combinations)
            self.random.shuffle(order)
            for combination in order:
                yield number, combination

    def record(self, to=None, **fields):
        fields = {"experiment": self.experiment, "time": time.time(),
                  "load_average": os.getloadavg()[0], **fields}
        with open(os.path.join(self.options.output, f"{to or self.experiment}.jsonl"), "a") as f:
            f.write(json.dumps(fields) + "\n")

    def load(self, server, **options):
        """Runs the load generator once and returns its result."""
        command = [self.options.loadgen, "--port", server.port, "--seed",
                   self.random.randrange(1 << 30)]
        for name, value in options.items():
            command += ["--" + name.replace("_", "-"), value]
        run = subprocess.run([str(c) for c in command], capture_output=True, text=True)
        if run.returncode != 0:
            raise RuntimeError(f"loadgen failed: {run.stderr}")
        result = json.loads(run.stdout)
        if result["errors"]:
            raise RuntimeError(f"error replies: {run.stderr}")
        return result

    def fill(self, server, keys, value_size=100, first_key=0):
        self.load(server, clients=16, pipeline=max(1, min(64, 100_000 // (value_size + 1))),
                  requests=keys, value_size=value_size, sequential=1, first_key=first_key)

    def measure(self, server, warmup, **options):
        """One discarded and one measured run. Returns the fields to record."""
        self.load(server, **{**options, "requests": warmup})
        cpu, _, writes = server.usage()
        result = self.load(server, **options)
        cpu_after, rss, writes_after = server.usage()
        if options.get("get_percent") and result["misses"]:
            raise RuntimeError(f"{result['misses']} keys were missing")
        requests = result["requests"]
        fields = {"server": server.kind, "wal": server.wal, **options, **result,
                  "server_cpu_us_per_request": (cpu_after - cpu) / 1000 / requests, "rss": rss}
        if server.kind == "quicksilver":
            # Every log commit is exactly one write call, and sockets use send().
            fields["log_writes"] = writes_after - writes
        return fields

    def workload(self, number, kind, wal, keys=100_000, **options):
        with Server(self, kind, wal) as server:
            self.fill(server, keys, options.get("value_size", 100))
            fields = self.measure(server, warmup=options["requests"] // 4, keys=keys, **options)
            self.record(round=number, **fields)

    def probe_disk(self, number):
        """The cost of appending 4 KiB and syncing, without any server."""
        path = os.path.join(self.data, "probe")
        fd = os.open(path, os.O_CREAT | os.O_WRONLY)
        times = []
        for i in range(500):
            os.pwrite(fd, b"x" * 4096, i * 4096)
            start = time.perf_counter()
            os.fdatasync(fd)
            times.append((time.perf_counter() - start) * 1e6)
        os.close(fd)
        os.unlink(path)
        times.sort()
        self.record(to="disk", round=number, p50_us=times[249], p95_us=times[474],
                    p99_us=times[494], max_us=times[-1])

    # Experiments.

    def run_main(self):
        """The initial configuration: 100,000 requests, 50 clients, 100-byte values."""
        combinations = [(kind, wal, share) for kind, wal in self.servers()
                        for share in (100, 90, 10, 0)]
        for number, (kind, wal, share) in self.rounds(7, combinations):
            self.workload(number, kind, wal, clients=50, requests=100_000, get_percent=share)

    def run_clients(self):
        combinations = [(kind, wal, 0, n) for kind, wal in self.servers()
                        for n in (1, 10, 100, 500)]
        combinations += [(kind, None, 100, n) for kind, _ in self.servers([None])
                         for n in (1, 10, 100, 500)]
        for number, (kind, wal, share, clients) in self.rounds(3, combinations):
            # One client per sync would take minutes for 100,000 requests.
            requests = min(100_000, 2_000 * clients) if wal == "always" else (
                30_000 if clients == 1 else 100_000)
            self.workload(number, kind, wal, clients=clients, requests=requests,
                          get_percent=share)

    def run_values(self):
        combinations = [(kind, wal, share, size)
                        for kind, wal in self.servers([None, "always", "never"])
                        for share in (100, 0) for size in (16, 1024, 16384)
                        if share == 0 or wal is None]
        for number, (kind, wal, share, size) in self.rounds(3, combinations):
            # Bounds the log to about 60 MB per server.
            requests = min(100_000, 30_000_000 // size)
            self.workload(number, kind, wal, clients=50, requests=requests, get_percent=share,
                          value_size=size, keys=1_000 if size > 10_000 else 10_000)

    def run_pipeline(self):
        combinations = [(kind, wal, share, depth) for kind, wal in self.servers()
                        for share in (100, 0) for depth in (10, 100)
                        if share == 0 or wal is None]
        for number, (kind, wal, share, depth) in self.rounds(3, combinations):
            requests = 200_000 if wal else 1_000_000
            self.workload(number, kind, wal, clients=50, requests=requests, get_percent=share,
                          pipeline=depth)

    def run_connections(self):
        combinations = [(kind, idle) for kind, _ in self.servers([None])
                        for idle in (0, 1_000, 5_000)]
        for number, (kind, idle) in self.rounds(3, combinations):
            with Server(self, kind) as server:
                self.fill(server, 100_000)
                before = server.usage()[1]
                sockets = [socket.create_connection(("127.0.0.1", server.port))
                           for _ in range(idle)]
                # One request each, so that all are set up and have been used.
                for s in sockets:
                    s.sendall(encode("PING"))
                for s in sockets:
                    s.recv(100)
                idle_rss = server.usage()[1] - before
                self.record(round=number, idle=idle, idle_rss=idle_rss, **self.measure(
                    server, warmup=25_000, clients=50, requests=100_000, get_percent=100,
                    keys=100_000))
                for s in sockets:
                    s.close()

    def run_memory(self):
        combinations = [(kind, size, keys) for kind, _ in self.servers([None])
                        for size, keys in ((8, 500_000), (100, 500_000), (1024, 100_000),
                                           (10240, 10_000))]
        for number, (kind, size, keys) in self.rounds(3, combinations):
            with Server(self, kind) as server:
                before = server.usage()[1]
                self.fill(server, keys, size)
                info = server.info()
                fields = {name: int(info[name]) for name in (
                    "used_memory_dataset", "used_memory_index", "used_memory") if name in info}
                self.record(round=number, server=kind, value_size=size, keys=keys,
                            rss_before=before, rss=server.usage()[1], **fields)

    def run_eviction(self):
        """SETs of new keys that each evict one, SETs of new keys that need not, and
        overwrites. Pipelined, so that the server's CPU is the bottleneck."""
        keys, requests = 100_000, 500_000
        combinations = [(kind, mode) for kind, _ in self.servers([None])
                        for mode in ("overwrite", "insert", "insert+evict")]
        # Both servers get a limit that exactly fits the initial keys.
        limits = {}
        for kind, _ in self.servers([None]):
            with Server(self, kind) as server:
                self.fill(server, keys)
                info = server.info()
                limits[kind] = int(info["used_memory_dataset" if kind == "quicksilver"
                                        else "used_memory"])
        for number, (kind, mode) in self.rounds(5, combinations):
            limit = limits[kind] if mode == "insert+evict" else None
            with Server(self, kind, max_memory=limit) as server:
                self.fill(server, keys)
                # Warm-up with further new keys.
                self.load(server, clients=50, pipeline=16, requests=100_000, sequential=1,
                          first_key=keys)
                evicted = int(server.info()["evicted_keys"])
                cpu = server.usage()[0]
                options = dict(clients=50, pipeline=16, requests=requests, keys=keys)
                if mode != "overwrite":
                    options.update(sequential=1, first_key=2 * keys)
                result = self.load(server, **options)
                self.record(round=number, server=kind, mode=mode, limit=limit, **{**options, **result},
                            server_cpu_us_per_request=(server.usage()[0] - cpu) / 1000 / requests,
                            evicted=int(server.info()["evicted_keys"]) - evicted)
        self.run_eviction_stall()

    def run_eviction_stall(self):
        """One large write into a store full of tiny keys."""
        for number in range(self.options.rounds or 5):
            for size in (1 << 20, 4 << 20, 16 << 20):
                with Server(self, "quicksilver", max_memory="32mb") as server:
                    self.fill(server, 350_000, value_size=8)
                    before = int(server.info()["evicted_keys"])
                    request = encode("SET", "big", b"x" * size)
                    with socket.create_connection(("127.0.0.1", server.port)) as s:
                        s.sendall(request[:-1])
                        time.sleep(0.2)  # The final byte alone triggers the eviction.
                        start = time.perf_counter()
                        s.sendall(request[-1:])
                        assert s.recv(100) == b"+OK\r\n"
                        elapsed = time.perf_counter() - start
                    self.record(round=number, server="quicksilver", mode="stall", value_size=size,
                                stall_ms=elapsed * 1000,
                                evicted=int(server.info()["evicted_keys"]) - before)

    def run_recovery(self):
        """Restart after logs of different length. `unique` logs create one key per
        record; `overwrite` logs rewrite 1,000 keys, so most records are obsolete."""
        combinations = [(kind, shape, operations) for kind, _ in self.servers([None])
                        for shape in ("unique", "overwrite")
                        for operations in (10_000, 100_000, 500_000)]
        for number, (kind, shape, operations) in self.rounds(5, combinations):
            directory = self.new_directory()
            server = Server(self, kind, "never", directory=directory)
            keys = operations if shape == "unique" else 1_000
            if shape == "unique":
                self.fill(server, operations)
            else:
                self.fill(server, keys)
                self.load(server, clients=16, pipeline=64, requests=operations - keys, keys=keys)
            server.stop()
            size = 0
            for root, _, files in os.walk(directory):
                for name in files:
                    path = os.path.join(root, name)
                    size += os.path.getsize(path)
                    fd = os.open(path, os.O_RDONLY)
                    os.fsync(fd)
                    # So that recovery reads from the (virtual) disk, not from memory.
                    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
                    os.close(fd)
            for cache in ("dropped", "warm"):
                server = Server(self, kind, "never", directory=directory)
                if server.keys() != keys:
                    raise RuntimeError(f"recovered {server.keys()} keys instead of {keys}")
                self.record(round=number, server=kind, shape=shape, operations=operations,
                            keys=keys, log_bytes=size, page_cache=cache,
                            seconds=server.ready_after)
                server.stop()
            shutil.rmtree(directory)

    def run_cpu(self):
        """How the server's CPU time divides into its own code and the kernel's."""
        def ticks(server):
            with open(f"/proc/{server.process.pid}/stat") as f:
                fields = f.read().rsplit(")", 1)[1].split()
            return int(fields[11]), int(fields[12])

        combinations = [(kind, share, depth) for kind, _ in self.servers([None])
                        for share in (100, 0) for depth in (1, 100)]
        for number, (kind, share, depth) in self.rounds(3, combinations):
            with Server(self, kind) as server:
                self.fill(server, 100_000)
                # Long enough for the 10 ms resolution of these counters.
                options = dict(clients=50, requests=400_000 if depth == 1 else 3_000_000,
                               get_percent=share, pipeline=depth, keys=100_000)
                self.load(server, **{**options, "requests": 50_000})
                user, system = ticks(server)
                result = self.load(server, **options)
                user_after, system_after = ticks(server)
                scale = 1e6 / os.sysconf("SC_CLK_TCK") / options["requests"]
                self.record(round=number, server=kind, **{**options, **result},
                            user_us=(user_after - user) * scale,
                            system_us=(system_after - system) * scale)

    def run_checksum(self):
        for number in range(self.options.rounds or 5):
            run = subprocess.run([os.path.join(self.options.build, "benchmarks", "crc32c_bench")],
                                 capture_output=True, text=True, check=True)
            for line in run.stdout.splitlines():
                self.record(round=number, **json.loads(line))

    def run_crosscheck(self):
        """The same workloads measured by redis-benchmark, to validate our generator."""
        if not self.options.redis_benchmark:
            raise RuntimeError("needs --redis-benchmark")
        combinations = [(kind, tool, share) for kind, _ in self.servers([None])
                        for tool in ("loadgen", "redis-benchmark") for share in (0, 100)]
        for number, (kind, tool, share) in self.rounds(5, combinations):
            with Server(self, kind) as server:
                self.fill(server, 100_000)
                options = dict(clients=50, requests=100_000, get_percent=share, keys=100_000)
                if tool == "loadgen":
                    self.record(round=number, tool=tool,
                                **self.measure(server, warmup=25_000, **options))
                    continue
                for requests in (25_000, 100_000):
                    run = subprocess.run(
                        [self.options.redis_benchmark, "-p", str(server.port), "-c", "50", "-n",
                         str(requests), "-d", "100", "-r", "100000", "--threads", "4", "--csv",
                         *(["GET"] if share else ["SET"]), "key:__rand_int__",
                         *([] if share else ["x" * 100])],
                        capture_output=True, text=True, check=True)
                columns = run.stdout.strip().split("\n")[-1].replace('"', "").split(",")[-7:]
                values = [float(c) for c in columns]
                self.record(round=number, tool=tool, server=kind, wal=None, **options,
                            rps=values[0], p50_us=values[3] * 1000, p95_us=values[4] * 1000,
                            p99_us=values[5] * 1000)


def describe_environment(options):
    def output(*command):
        try:
            return subprocess.run(command, capture_output=True, text=True).stdout.strip()
        except OSError:
            return None

    with open("/proc/cpuinfo") as f:
        cpu = re.search(r"model name\s*: (.*)", f.read()).group(1)
    with open("/proc/meminfo") as f:
        memory_kb = int(f.readline().split()[1])
    with open("/etc/os-release") as f:
        os_name = re.search(r'PRETTY_NAME="(.*)"', f.read()).group(1)
    cache = {}
    with open(os.path.join(options.build, "CMakeCache.txt")) as f:
        for line in f:
            if match := re.match(r"(CMAKE_BUILD_TYPE|CMAKE_CXX_COMPILER|CMAKE_CXX_FLAGS\w*|"
                                 r"QUICKSILVER_SANITIZE):\w+=(.*)", line):
                cache[match.group(1)] = match.group(2)
    if cache["CMAKE_BUILD_TYPE"] != "Release" or cache.get("QUICKSILVER_SANITIZE") == "ON":
        sys.exit("error: not an optimized release build")
    return {
        "date": datetime.datetime.now().astimezone().isoformat(timespec="seconds"),
        "commit": options.commit,
        "cpu": cpu, "logical_cpus": os.cpu_count(), "memory_kb": memory_kb,
        "virtualization": output("systemd-detect-virt"),
        "os": os_name, "kernel": platform.release(), "libc": " ".join(platform.libc_ver()),
        "filesystem": output("findmnt", "-no", "FSTYPE,SOURCE,OPTIONS", "-T", options.data),
        "host": options.host_note,
        "compiler": output(cache["CMAKE_CXX_COMPILER"], "--version").split("\n")[0],
        "build": cache,
        "redis": output(options.redis, "--version") if options.redis else None,
        "server_cpus": sorted(SERVER_CPUS),
        "seed": options.seed,
    }


def main():
    names = [n[4:] for n in dir(Bench) if n.startswith("run_") and n != "run_eviction_stall"]
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("experiments", nargs="+", choices=names)
    parser.add_argument("--build", required=True, help="CMake build directory (Release)")
    parser.add_argument("--data", required=True, help="scratch directory on a native filesystem")
    parser.add_argument("--output", required=True, help="directory for the results")
    parser.add_argument("--redis", help="redis-server binary to compare with")
    parser.add_argument("--redis-benchmark", help="needed by the crosscheck experiment")
    parser.add_argument("--commit", default="unknown", help="recorded with the results")
    parser.add_argument("--host-note", default="", help="recorded with the results")
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--rounds", type=int, help="override, e.g. 1 for a trial run")
    options = parser.parse_args()
    options.quicksilver = os.path.join(options.build, "quicksilver")
    options.loadgen = os.path.join(options.build, "benchmarks", "loadgen")

    environment = describe_environment(options)
    if re.match(r"(9p|drvfs|tmpfs|nfs|fuse)", environment["filesystem"]):
        sys.exit(f"error: {options.data} is not on a native filesystem")
    os.makedirs(options.data, exist_ok=True)
    lock = open(os.path.join(options.data, "lock"), "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        sys.exit("error: another benchmark is running, which would distort both")
    bench = Bench(options)
    with open(os.path.join(options.output, "environment.jsonl"), "a") as f:
        f.write(json.dumps({"experiments": options.experiments, **environment}) + "\n")
    try:
        for name in options.experiments:
            bench.experiment = name
            start = time.monotonic()
            getattr(bench, "run_" + name)()
            print(f"{name}: {time.monotonic() - start:.0f} s", flush=True)
    finally:
        shutil.rmtree(bench.data)


if __name__ == "__main__":
    main()
