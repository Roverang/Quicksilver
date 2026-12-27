# Recording the demonstration

`scripts/demo.py` starts a real server, checks every reply and prints the same output
on every run, so a recording can be repeated at any time. It needs Linux or WSL, and
no Quicksilver server has to be running.

## Prepare

```sh
scripts/check.sh release         # build and test
scripts/demo.py --pause 2        # rehearse; takes about half a minute
```

Use a terminal of about 100 columns by 30 rows with a large font. The longest line has
72 characters. `--pause` sets the seconds between sections; the commands within a
section follow at a quarter of that.

## Record

With [asciinema](https://docs.asciinema.org/manual/cli/), which records text rather
than video:

```sh
asciinema rec --command "scripts/demo.py --pause 2" demo.cast
asciinema play demo.cast
```

To show it where only images work, such as a README, convert it to a GIF with
[agg](https://docs.asciinema.org/manual/agg/):

```sh
agg --font-size 20 demo.cast demo.gif
```

These commands follow the tools' documentation. The repository contains no recording,
and the tools are not part of the tests. Any screen recorder works as well.

## Before sharing

- The script must end with `All replies were as expected.` If it stops with
  `demo failed`, do not use the recording.
- `asciinema upload` publishes the recording. Watch it first, and check that the title
  and prompt show nothing private. With `--command`, no shell prompt is recorded.
- The demonstration shows behavior, not speed. Its pauses are artificial, so it says
  nothing about performance.

## What to say

| Section | Point to make |
|---|---|
| SET and GET | Any RESP2 client works, including `redis-cli` |
| TTL expiration | An expired key is never visible, even before its memory is reclaimed |
| LRU eviction | `photo:2` goes because reading `photo:1` made that one more recent |
| Write-ahead log | Record 7 holds the eviction and the write that caused it, so a crash cannot separate them |
| Forced termination | `SIGKILL` cannot be caught, so nothing is saved at this point |
| Recovery | Everything acknowledged is back, and expired and evicted keys stay gone |
