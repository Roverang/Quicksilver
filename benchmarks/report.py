#!/usr/bin/env python3
"""Turns raw results into the tables and charts of docs/benchmarks.md.

    python3 benchmarks/report.py benchmarks/results/<name>

Text between `<!-- table:NAME -->` and `<!-- end -->` is replaced. Every table cell is
the median of all measured runs, followed by the smallest and largest value.
"""

import collections
import json
import math
import os
import re
import statistics
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DOCUMENT = os.path.join(ROOT, "docs", "benchmarks.md")
IMAGES = os.path.join(ROOT, "docs", "images")

NAMES = {"quicksilver": "Quicksilver", "redis": "Redis"}
COLORS = {"quicksilver": "#257de0", "redis": "#f47230"}
POLICIES = [None, "never", "everysec", "always"]
MIXES = {100: "GET only", 90: "90% GET", 10: "10% GET", 0: "SET only"}


def policy_name(wal):
    return "off" if wal is None else wal


class Results:
    def __init__(self, directory):
        self.rows = collections.defaultdict(list)
        for name in sorted(os.listdir(directory)):
            if name.endswith(".jsonl") and name != "environment.jsonl":
                with open(os.path.join(directory, name)) as f:
                    self.rows[name[:-6]] = [json.loads(line) for line in f]

    def values(self, experiment, field, **where):
        rows = [r for r in self.rows[experiment]
                if all(r.get(k) == v for k, v in where.items())]
        if not rows:
            raise KeyError(f"no results: {experiment} {where}")
        return [r[field] if isinstance(field, str) else field(r) for r in rows]


def number(value):
    if value < 0.095:
        return f"{value:.3f}" if value else "0"
    if value >= 100:
        return f"{value:,.0f}"
    return f"{value:.1f}" if value >= 10 else f"{value:.2f}"


def spread(values, scale=1.0):
    values = [v * scale for v in values]
    low, mid, high = min(values), statistics.median(values), max(values)
    return f"{number(mid)} ({number(low)}–{number(high)})"


def markdown(header, rows):
    lines = ["| " + " | ".join(header) + " |",
             "|" + "|".join("---" if i == 0 else "---:" for i in range(len(header))) + "|"]
    return "\n".join(lines + ["| " + " | ".join(row) + " |" for row in rows])


# Tables.

def table_main(r, mix):
    rows = []
    for wal in POLICIES:
        for server in NAMES:
            where = dict(server=server, wal=wal, get_percent=mix)
            rows.append([f"{policy_name(wal)}, {NAMES[server]}",
                         spread(r.values("main", "rps", **where), 1e-3),
                         *(spread(r.values("main", f, **where), 1e-3)
                           for f in ("p50_us", "p95_us", "p99_us")),
                         spread(r.values("main", "server_cpu_us_per_request", **where))])
    return markdown(["Persistence, server", "1,000 requests/s", "p50 ms", "p95 ms", "p99 ms",
                     "Server CPU µs/request"], rows)


def table_clients(r, field, scale):
    rows = []
    for mix, wal in [(100, None)] + [(0, w) for w in POLICIES]:
        for server in NAMES:
            rows.append([f"{MIXES[mix].split()[0]}, {policy_name(wal)}, {NAMES[server]}"] + [
                spread(r.values("clients", field, server=server, wal=wal, get_percent=mix,
                                clients=n), scale) for n in (1, 10, 100, 500)])
    return markdown(["Command, persistence, server", "1 client", "10", "100", "500"], rows)


def table_values(r):
    rows = []
    for mix, wal in ((100, None), (0, None), (0, "never"), (0, "always")):
        for server in NAMES:
            cells = [f"{MIXES[mix].split()[0]}, {policy_name(wal)}, {NAMES[server]}"]
            for size in (16, 1024, 16384):
                cells.append(spread(r.values("values", "rps", server=server, wal=wal,
                                             get_percent=mix, value_size=size), 1e-3))
            rows.append(cells)
    return markdown(["Command, persistence, server", "16 B", "1 KiB", "16 KiB"], rows)


def table_pipeline(r):
    rows = []
    for mix, wal in [(100, None)] + [(0, w) for w in POLICIES]:
        for server in NAMES:
            where = dict(server=server, wal=wal, get_percent=mix)
            rows.append([f"{MIXES[mix].split()[0]}, {policy_name(wal)}, {NAMES[server]}",
                         spread(r.values("main", "rps", **where), 1e-3),
                         *(spread(r.values("pipeline", "rps", pipeline=p, **where), 1e-3)
                           for p in (10, 100)),
                         spread(r.values("pipeline", "p99_us", pipeline=100, **where), 1e-3)])
    return markdown(["Command, persistence, server", "Not pipelined", "10 per batch",
                     "100 per batch", "p99 ms at 100"], rows)


def table_sync(r):
    rows = []
    for source, clients in (("clients", 1), ("clients", 10), ("main", 50), ("clients", 100),
                            ("clients", 500)):
        where = dict(server="quicksilver", wal="always", get_percent=0, clients=clients)
        rows.append([str(clients),
                     spread(r.values(source, lambda x: x["requests"] / x["log_writes"], **where)),
                     spread(r.values(source, lambda x: x["log_writes"] / x["seconds"], **where)),
                     spread(r.values(source, lambda x: x["seconds"] / x["log_writes"] * 1000,
                                     **where)),
                     spread(r.values(source, "rps", **where), 1e-3)])
    return markdown(["Clients", "SETs per sync", "Syncs/s", "ms per loop iteration",
                     "1,000 SETs/s"], rows)


def table_probe(r):
    return markdown(["", "p50 ms", "p95 ms", "p99 ms", "Maximum ms"], [
        ["4 KiB append + `fdatasync`"] + [spread(r.values("disk", f), 1e-3) for f in (
            "p50_us", "p95_us", "p99_us", "max_us")]])


def table_connections(r):
    rows = []
    for server in NAMES:
        for idle in (0, 1000, 5000):
            where = dict(server=server, idle=idle)
            rows.append([f"{NAMES[server]}, {idle:,} idle",
                         spread(r.values("connections", "rps", **where), 1e-3),
                         spread(r.values("connections", "p99_us", **where), 1e-3),
                         "–" if idle == 0 else spread(r.values(
                             "connections", lambda x: x["idle_rss"] / x["idle"] / 1024, **where))])
    return markdown(["Server, idle connections", "1,000 GETs/s", "p99 ms",
                     "KiB per idle connection"], rows)


def memory_per_key(row):
    return (row["rss"] - row["rss_before"]) / row["keys"]


def table_memory(r):
    rows = []
    for size, keys in ((8, 500_000), (100, 500_000), (1024, 100_000), (10240, 10_000)):
        cells = [f"{size:,} B × {keys:,}", f"{16 + size:,}"]
        for server in NAMES:
            values = r.values("memory", memory_per_key, server=server, value_size=size)
            cells += [spread(values), f"{statistics.median(values) / (16 + size):.2f}"]
        rows.append(cells)
    return markdown(["Values × keys", "Payload B/key", "Quicksilver B/key", "Factor",
                     "Redis B/key", "Factor"], rows)


EVICTION_MODES = {"overwrite": "Overwrite", "insert": "Insert",
                  "insert+evict": "Insert and evict one"}


def table_eviction(r):
    rows = []
    for mode, label in EVICTION_MODES.items():
        for server in NAMES:
            where = dict(server=server, mode=mode)
            rows.append([f"{label}, {NAMES[server]}",
                         spread(r.values("eviction", "server_cpu_us_per_request", **where)),
                         spread(r.values("eviction", "rps", **where), 1e-3),
                         spread(r.values("eviction", "p99_us", **where), 1e-3),
                         spread(r.values("eviction", lambda x: x["evicted"] / x["requests"],
                                         **where))])
    return markdown(["SET, server", "Server CPU µs/request", "1,000 requests/s", "p99 ms",
                     "Evictions per SET"], rows)


def table_stall(r):
    rows = []
    for size in (1 << 20, 4 << 20, 16 << 20):
        where = dict(mode="stall", value_size=size)
        rows.append([f"{size >> 20} MiB", spread(r.values("eviction", "evicted", **where)),
                     spread(r.values("eviction", "stall_ms", **where))])
    return markdown(["Value written", "Keys evicted", "Time to reply, ms"], rows)


def table_recovery(r):
    rows = []
    for shape in ("unique", "overwrite"):
        for operations in (10_000, 100_000, 500_000):
            for server in NAMES:
                where = dict(server=server, shape=shape, operations=operations)
                rows.append([f"{operations:,} {shape}, {NAMES[server]}",
                             number(statistics.median(r.values("recovery", "log_bytes", **where))
                                    / 1e6),
                             *(spread(r.values("recovery", "seconds", page_cache=cache, **where),
                                      1e3) for cache in ("dropped", "warm"))])
    return markdown(["Log records, server", "Log MB", "ms, page cache dropped",
                     "ms, page cache warm"], rows)


def table_cpu(r):
    rows = []
    for depth in (1, 100):
        for mix in (100, 0):
            for server in NAMES:
                where = dict(server=server, get_percent=mix, pipeline=depth)
                batch = "not pipelined" if depth == 1 else "100 per batch"
                rows.append([f"{MIXES[mix].split()[0]}, {batch}, {NAMES[server]}",
                             *(spread(r.values("cpu", f, **where))
                               for f in ("user_us", "system_us")),
                             spread(r.values("cpu", lambda x: 100 * (
                                 x["user_us"] + x["system_us"]) * x["rps"] / 1e6, **where))])
    return markdown(["Command, server", "User µs/request", "Kernel µs/request",
                     "Server CPU use, % of one core"], rows)


def table_checksum(r):
    rows = []
    for size in (100, 1024, 16384):
        where = dict(value_size=size)
        rows.append([f"{size:,} B", spread(r.values("checksum", "crc32c_us", **where)),
                     spread(r.values("checksum", "portable_us", **where)),
                     spread(r.values("checksum", "copy_us", **where))])
    return markdown(["Value", "CRC-32C µs", "Without SSE 4.2 µs", "Copy µs"], rows)


def table_values_cpu(r):
    rows = []
    for wal in (None, "never"):
        for server in NAMES:
            rows.append([f"{policy_name(wal)}, {NAMES[server]}"] + [
                spread(r.values("values", "server_cpu_us_per_request", server=server, wal=wal,
                                get_percent=0, value_size=size)) for size in (16, 1024, 16384)])
    return markdown(["Persistence, server", "16 B", "1 KiB", "16 KiB"], rows)


def table_crosscheck(r):
    rows = []
    for server in NAMES:
        for mix in (100, 0):
            for tool in ("loadgen", "redis-benchmark"):
                where = dict(server=server, get_percent=mix, tool=tool)
                rows.append([f"{NAMES[server]}, {MIXES[mix].split()[0]}, `{tool}`",
                             *(spread(r.values("crosscheck", f, **where), 1e-3)
                               for f in ("rps", "p50_us", "p99_us"))])
    return markdown(["Server, command, tool", "1,000 requests/s", "p50 ms", "p99 ms"], rows)


# Charts: static SVG with a white background, since GitHub shows them as images.

INK, SECONDARY, GRID = "#191919", "#666666", "#e4e4e4"
FONT = 'font-family="system-ui, -apple-system, Segoe UI, sans-serif"'


def text(x, y, content, anchor="start", size=12, color=SECONDARY, weight="normal"):
    content = content.replace("&", "&amp;").replace("<", "&lt;")
    return (f'<text x="{x:.1f}" y="{y:.1f}" text-anchor="{anchor}" font-size="{size}" '
            f'fill="{color}" font-weight="{weight}">{content}</text>')


def nice_ticks(maximum):
    step = 10 ** math.floor(math.log10(maximum / 4))
    step = next(step * m for m in (1, 2, 2.5, 5, 10) if step * m * 5 >= maximum)
    return [step * i for i in range(math.ceil(maximum / step - 1e-9) + 1)]


def tick_label(value):
    return f"{value:g}" if value < 1000 else f"{value:,.0f}"


def save(name, width, height, title, subtitle, body):
    legend_x = 24
    legend = []
    for server, label in NAMES.items():
        legend.append(f'<rect x="{legend_x}" y="62" width="10" height="10" rx="2" '
                      f'fill="{COLORS[server]}"/>' + text(legend_x + 16, 71, label))
        legend_x += 110
    with open(os.path.join(IMAGES, name), "w", encoding="utf-8", newline="\n") as f:
        f.write(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" '
                f'width="{width}" height="{height}" {FONT} role="img" aria-label="{title}">\n'
                f'<rect width="{width}" height="{height}" fill="#ffffff"/>\n'
                + text(24, 28, title, size=16, color=INK, weight="600") + "\n"
                + text(24, 47, subtitle) + "\n" + "\n".join(legend + body) + "\n</svg>\n")


def y_axis(ticks, left, right, top, bottom):
    def y(value):
        return bottom - (bottom - top) * value / ticks[-1]
    marks = []
    for t in ticks:
        marks.append(f'<line x1="{left}" x2="{right}" y1="{y(t):.1f}" y2="{y(t):.1f}" '
                     f'stroke="{GRID}"/>' + text(left - 8, y(t) + 4, tick_label(t), "end", 11))
    return y, marks


def bar_chart(name, title, subtitle, groups):
    """groups: [(label, {server: values})]. Bars are medians, whiskers the full range."""
    width, height, left, top, bottom = 720, 360, 64, 96, 316
    ticks = nice_ticks(max(max(v) for _, g in groups for v in g.values()))
    y, body = y_axis(ticks, left, width - 24, top, bottom)
    slot = (width - 24 - left) / len(groups)
    for i, (label, by_server) in enumerate(groups):
        center = left + slot * (i + 0.5)
        for j, (server, values) in enumerate(by_server.items()):
            x = center - 45 + j * 47  # Room for the value beside each whisker.
            mid = y(statistics.median(values))
            radius = min(4, bottom - mid)
            body.append(f'<path d="M{x:.1f},{bottom} V{mid + radius:.1f} q0,-{radius:.1f} 4,'
                        f'-{radius:.1f} h16 q4,0 4,{radius:.1f} V{bottom} Z" '
                        f'fill="{COLORS[server]}"/>')
            low, high = y(min(values)), y(max(values))
            body.append(f'<path d="M{x + 12:.1f},{low:.1f} V{high:.1f} M{x + 8:.1f},{low:.1f} h8 '
                        f'M{x + 8:.1f},{high:.1f} h8" stroke="{INK}" fill="none"/>')
            body.append(text(x + 12, min(mid, high) - 7, number(statistics.median(values)),
                             "middle", 11, INK))
        body.append(text(center, bottom + 20, label, "middle"))
    body.append(f'<line x1="{left}" x2="{width - 24}" y1="{bottom}" y2="{bottom}" '
                f'stroke="{SECONDARY}"/>')
    save(name, width, height, title, subtitle, body)


def line_chart(name, title, subtitle, panels, x_label):
    """panels: [(label, {server: {x: values}})] side by side, with a logarithmic x axis."""
    width, height, top, bottom = 720, 360, 118, 296
    body = []
    panel_width = (width - 24) / len(panels)
    for p, (label, by_server) in enumerate(panels):
        left, right = panel_width * p + 64, panel_width * (p + 1) - 8
        ticks = nice_ticks(max(max(v) for s in by_server.values() for v in s.values()))
        y, axis = y_axis(ticks, left, right, top, bottom)
        body += axis + [text(left, top - 14, label, size=13, color=INK, weight="600")]
        xs = sorted(next(iter(by_server.values())))
        low, high = math.log(xs[0]), math.log(xs[-1])

        def x(value):
            return left + 14 + (right - left - 28) * (math.log(value) - low) / (high - low)

        for value in xs:
            body.append(text(x(value), bottom + 18, f"{value:,}", "middle", 11))
        body.append(text((left + right) / 2, bottom + 38, x_label, "middle"))
        for server, points in by_server.items():
            color = COLORS[server]
            medians = [(x(v), y(statistics.median(points[v]))) for v in xs]
            body.append('<polyline points="' + " ".join(f"{a:.1f},{b:.1f}" for a, b in medians) +
                        f'" fill="none" stroke="{color}" stroke-width="2" '
                        'stroke-linejoin="round" stroke-linecap="round"/>')
            for value, (a, b) in zip(xs, medians):
                body.append(f'<line x1="{a:.1f}" x2="{a:.1f}" y1="{y(min(points[value])):.1f}" '
                            f'y2="{y(max(points[value])):.1f}" stroke="{color}"/>'
                            f'<circle cx="{a:.1f}" cy="{b:.1f}" r="4" fill="{color}" '
                            'stroke="#ffffff" stroke-width="2"/>')
    save(name, width, height, title, subtitle, body)


def draw_charts(r):
    os.makedirs(IMAGES, exist_ok=True)

    def thousands(experiment, **where):
        return [v / 1000 for v in r.values(experiment, "rps", **where)]

    bar_chart("bench-persistence.svg", "SET throughput by persistence setting",
              "1,000 requests/s; 50 clients, 100-byte values, not pipelined. "
              "Bars: median of 7 runs; whiskers: full range",
              [(policy_name(w), {s: thousands("main", server=s, wal=w, get_percent=0)
                                 for s in NAMES}) for w in POLICIES])
    line_chart("bench-clients.svg", "SET throughput by number of clients",
               "1,000 requests/s; the vertical scales differ. "
               "Points: median of 3 runs; vertical lines: full range",
               [(label, {s: {n: thousands("clients", server=s, wal=w, get_percent=0, clients=n)
                             for n in (1, 10, 100, 500)} for s in NAMES})
                for label, w in (("Persistence off", None), ("Sync always", "always"))],
               "Clients (logarithmic)")
    bar_chart("bench-memory.svg", "Process memory per byte of keys and values",
              "Growth of resident memory divided by payload; 16-byte keys. 1.0 would be no "
              "overhead",
              [(f"{size:,}-byte values", {s: [memory_per_key(x) / (16 + size) for x in
                                              r.rows["memory"] if x["server"] == s and
                                              x["value_size"] == size] for s in NAMES})
               for size in (8, 100, 1024, 10240)])
    bar_chart("bench-eviction.svg", "Server CPU time per SET, with and without eviction",
              "Microseconds; 16 requests per batch, 100-byte values. "
              "Bars: median of 5 runs; whiskers: full range",
              [(label, {s: r.values("eviction", "server_cpu_us_per_request", server=s, mode=mode)
                        for s in NAMES}) for mode, label in EVICTION_MODES.items()])
    line_chart("bench-recovery.svg", "Restart time by number of log records",
               "Milliseconds, page cache dropped. "
               "Points: median of 5 runs; vertical lines: full range",
               [(label, {s: {n: [v * 1000 for v in r.values(
                   "recovery", "seconds", server=s, shape=shape, operations=n,
                   page_cache="dropped")] for n in (10_000, 100_000, 500_000)} for s in NAMES})
                for label, shape in (("One key per record", "unique"),
                                     ("1,000 keys overwritten", "overwrite"))],
               "Records (logarithmic)")


def main():
    r = Results(sys.argv[1])
    tables = {
        **{f"main-{mix}": table_main(r, mix) for mix in MIXES},
        "clients-rps": table_clients(r, "rps", 1e-3),
        "clients-p99": table_clients(r, "p99_us", 1e-3),
        "values": table_values(r), "pipeline": table_pipeline(r), "sync": table_sync(r),
        "probe": table_probe(r), "connections": table_connections(r),
        "memory": table_memory(r), "eviction": table_eviction(r), "stall": table_stall(r),
        "recovery": table_recovery(r), "checksum": table_checksum(r),
        "values-cpu": table_values_cpu(r), "cpu": table_cpu(r),
        "crosscheck": table_crosscheck(r),
    }
    draw_charts(r)
    if "--print" in sys.argv:
        for name, table in tables.items():
            print(f"## {name}\n{table}\n")
        return
    with open(DOCUMENT, encoding="utf-8") as f:
        document = f.read()
    for name, table in tables.items():
        document, count = re.subn(rf"(<!-- table:{name} -->\n).*?(<!-- end -->)",
                                  lambda m: f"{m.group(1)}{table}\n{m.group(2)}", document,
                                  flags=re.S)
        if count != 1:
            sys.exit(f"error: {count} places for table {name} in {DOCUMENT}")
    with open(DOCUMENT, "w", encoding="utf-8", newline="\n") as f:
        f.write(document)


if __name__ == "__main__":
    main()
