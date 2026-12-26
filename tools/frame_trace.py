#!/usr/bin/env python3
"""Reads the trace.bin RR7_TRACE writes (ridgeracer7/src/trace.hpp) and says, flip by flip, where each thread's time went.

    python tools/frame_trace.py trace.bin [--slow MS] [--csv out.csv] [--top N]

For every interval between two flips (the RSX's thread handing a flip on): each guest thread's time running the game's
code (holding a core token, in no call), waiting for a token (and who held the tokens meanwhile), and in each call into
the system; the RSX's waits; SPURS tasks' running time by program; an SPU thread group's busy time; the waits for the
RSX to go on from a hold. Then the flips slower than --slow (18 ms) against the rest, part by part, largest difference
first: what grows in the slow ones. Also the flips a second in the slowest one-second window.
"""
import argparse
import bisect
import collections
import csv
import heapq
import math
from pathlib import Path
import struct
import sys

KINDS = {1: "Enter", 2: "Leave", 3: "TokenTake", 4: "TokenWait", 5: "TokenGot", 6: "TokenGive", 7: "RsxWait", 8: "RsxDone", 9: "Flip",
         10: "TaskStart", 11: "TaskEnd", 12: "SpuWait", 13: "SpuWake", 14: "CatchUp", 15: "Thread", 16: "Part", 17: "Label"}
# Part's keys (trace.hpp's kPart...): the renderer's parts of the frame handed on at a flip.
PARTS = {1: "draws", 2: "renderer's draws", 3: "vertices", 4: "textures", 5: "programs found", 6: "constants", 7: "flushes",
         8: "pipelines made", 9: "KB written to the arenas", 10: "draws gathered (the RSX's own part)", 11: "the GPU's time", 12: "textures decoded",
         40: "the RSX's thread's processor time", 41: "new textures' images made", 42: "textures let go",
         43: "converting threads' jobs finished at flushes", 44: "flushes: pages watched", 45: "render thread waiting for commands",
         46: "render thread waiting at labels", 47: "render thread reading draws", 48: "commands' thread waiting for the render thread",
         49: "renderer's clears", 50: "GPU memory blocks allocated"}
for i, step in enumerate(("setup", "surfaces", "room in the batch", "textures' uploads", "texture sets", "rendering opened", "pipeline found",
                          "commands recorded")):
    PARTS[13 + i] = f"draw step: {step}"
RSX_WHAT = {1: "commands (put)", 2: "a label (semaphore acquire)", 3: "a jump", 4: "the last flip shown", 5: "the flip", 6: "clears"}
RSX = 0xFFFF0001
COMMANDS = 0xFFFF0002  # the commands' thread, where the RSX runs in two (rsx.cpp); RSX is then the render thread
IMPORT = 0x80000000
HEADER = struct.Struct("<8sIIQQ")
NAME = struct.Struct("<III")
EVENT = struct.Struct("<QIIIHH")


def read(path):
    try:
        with open(path, "rb") as f:
            data = f.read()
    except OSError as exc:
        sys.exit(f"{path}: {exc.strerror}")
    if len(data) < HEADER.size:
        sys.exit(f"{path}: truncated trace header")
    magic, version, nnames, count, lost = HEADER.unpack_from(data)
    if magic != b"RR7TRACE":
        sys.exit(f"{path}: not an RR7_TRACE file")
    if version != 1:
        sys.exit(f"{path}: version {version}, this reads 1")
    at = HEADER.size
    event_start = len(data) - count * EVENT.size
    if event_start < at or nnames > (event_start - at) // NAME.size:
        sys.exit(f"{path}: truncated event or name table")
    calls, names = {}, {}
    for _ in range(nnames):
        if at + NAME.size > event_start:
            sys.exit(f"{path}: truncated name table")
        space, key, n = NAME.unpack_from(data, at)
        at += NAME.size
        if n > event_start - at:
            sys.exit(f"{path}: truncated name")
        text = data[at:at + n].decode("utf-8", "replace")
        at += n
        (calls if space == 0 else names)[key] = text
    if at != event_start:
        sys.exit(f"{path}: unexpected bytes between the name and event tables")
    body = memoryview(data)[at:]
    latest, skew = 0, 0
    for timestamp, *_ in EVENT.iter_unpack(body):
        latest = max(latest, timestamp)
        skew = max(skew, latest - timestamp)

    def events():
        # Reservations and clock reads can happen in different orders. Keep enough events to cover the observed skew.
        held = []
        latest = 0
        for i, e in enumerate(EVENT.iter_unpack(body)):
            latest = max(latest, e[0])
            heapq.heappush(held, (e[0], i, e))
            while held and held[0][0] <= latest - skew:
                yield heapq.heappop(held)[2]
        while held:
            yield heapq.heappop(held)[2]
    return events, count, calls, names, lost


class Frames:
    """Sums of time by (part) for each flip interval, split where an interval crosses a flip."""

    def __init__(self, flips):
        self.flips = flips  # times of the flips, in order
        self.sums = [collections.Counter() for _ in range(max(len(flips) - 1, 0))]

    def add(self, part, t0, t1):
        if t1 <= t0 or len(self.flips) < 2:
            return
        i = max(bisect.bisect_right(self.flips, t0) - 1, 0)
        while i < len(self.sums) and t0 < t1:
            lo, hi = self.flips[i], self.flips[i + 1]
            a, b = max(t0, lo), min(t1, hi)
            if b > a:
                self.sums[i][part] += b - a
            if t1 <= hi:
                break
            i += 1

    def put(self, part, flip_index, amount):
        """An amount for the interval ending at the flip that emitted it."""
        i = flip_index - 1
        if 0 <= i < len(self.sums):
            self.sums[i][part] += amount

    def count(self, part, t):
        i = bisect.bisect_right(self.flips, t) - 1
        if 0 <= i < len(self.sums):
            self.sums[i][part] += 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("trace")
    ap.add_argument("--slow", type=float, default=18.0, help="a flip interval longer than this (ms) is slow")
    ap.add_argument("--csv", help="every flip's parts, one row each")
    ap.add_argument("--top", type=int, default=40, help="how many parts to list")
    args = ap.parse_args()
    if not math.isfinite(args.slow) or args.slow < 0:
        ap.error("--slow must be a finite nonnegative number")
    if args.top < 0:
        ap.error("--top must be nonnegative")
    events, count, calls, names, lost = read(args.trace)
    print(f"{count} events ({lost} lost to a full buffer)")
    flips, flip_numbers = [], []
    two = False
    for e in events():
        two = two or e[1] == COMMANDS
        if e[4] == 9 and e[1] == RSX:
            flips.append(e[0])
            flip_numbers.append((e[2] << 32) | e[3])
    if len(flips) < 2:
        sys.exit("fewer than two flips in the trace")
    fr = Frames(flips)
    start, end = flips[0], flips[-1]

    def call_name(key):
        return calls.get(key, f"call {key:#x}")

    # Per thread state.
    depth = collections.defaultdict(list)  # thread -> stack of (key, arg, since)
    holding = {}                            # thread -> since
    waiting = {}                            # thread -> since
    priority = {}
    holders_time = collections.Counter()   # (waiter, holder) -> ns
    last = {}                               # thread -> time of its last state change (for running time)
    rsx_open = {}
    task_open = {}
    spu_busy = {}
    waits_by_object = collections.Counter()
    flip_index = -1

    def thread_label(t):
        if t == RSX:
            return "RSX render thread" if two else "RSX"
        if t == COMMANDS:
            return "RSX commands' thread"
        p = priority.get(t)
        return f"{t:08x}" + (f"(p{p})" if p is not None else "")

    def close_running(t, now):
        """The thread's time since its last change, in whatever state it was in."""
        since = last.get(t)
        last[t] = now
        if since is None or now <= since:
            return
        if t in waiting:
            return  # (counted at TokenGot)
        stack = depth.get(t)
        if stack:
            fr.add(f"{thread_label(t)} in {call_name(stack[-1][0])}" + ("" if t in holding else " (no token)"), since, now)
        elif t in holding:
            fr.add(f"{thread_label(t)} running the game's code", since, now)

    def release_token(thread, now):
        since = holding.pop(thread, None)
        if since is not None:
            for waiter, waited_since in waiting.items():
                overlap = min(now, end) - max(since, waited_since, start)
                if overlap > 0:
                    holders_time[(waiter, thread)] += overlap

    def finish_wait(thread, since, now, lent=False):
        fr.add(f"{thread_label(thread)} waiting for a token" + (" (then lent)" if lent else ""), since, now)
        for holder, held_since in holding.items():
            overlap = min(now, end) - max(since, held_since, start)
            if overlap > 0:
                holders_time[(thread, holder)] += overlap

    def count_call(thread, entry, leave):
        key, arg, since = entry
        elapsed = min(leave, end) - max(since, start)
        if elapsed > 0:
            waits_by_object[(thread, call_name(key), arg)] += elapsed

    for (tm, thread, key, arg, kind, flags) in events():
        k = KINDS.get(kind)
        if k == "Thread":
            priority[thread] = key if key < 0x80000000 else key - (1 << 32)
            continue
        if k in ("Enter", "Leave", "TokenTake", "TokenWait", "TokenGot", "TokenGive"):
            close_running(thread, tm)
        if k == "Enter":
            depth[thread].append((key, arg, tm))
        elif k == "Leave":
            # (Matched by key: calls left without a Leave, above the one returning, are dropped; a Leave whose Enter was
            # before the trace began matches nothing.)
            stack = depth[thread]
            at = next((i for i in range(len(stack) - 1, -1, -1) if stack[i][0] == key), None)
            if at is None and key == 0 and stack:  # (a trace from before Leave carried its key: the innermost call)
                at = len(stack) - 1
            if at is not None:
                entry = stack[at]
                del stack[at:]
                if not stack:
                    count_call(thread, entry, tm)
        elif k == "TokenTake":
            release_token(thread, tm)
            holding[thread] = tm
        elif k == "TokenWait":
            release_token(thread, tm)
            waiting[thread] = tm
        elif k == "TokenGot":
            since = waiting.pop(thread, None)
            if since is not None:
                finish_wait(thread, since, tm, bool(flags))
            holding[thread] = tm
            last[thread] = tm
        elif k == "TokenGive":
            release_token(thread, tm)
        elif k == "RsxWait":
            rsx_open[(thread, key)] = tm
        elif k == "RsxDone":
            since = rsx_open.pop((thread, key), None)
            if since is not None:
                fr.add(f"{thread_label(thread)} {RSX_WHAT.get(key, key)}", since, tm)
        elif k == "TaskStart":
            task_open[thread] = (key, tm)
        elif k == "TaskEnd":
            got = task_open.pop(thread, None)
            if got:
                fr.add(f"task {names.get(got[0], got[0])}", got[1], tm)
                fr.count(f"task {names.get(got[0], got[0])} runs", got[1])
        elif k == "SpuWake":
            spu_busy[thread] = tm
        elif k == "SpuWait":
            since = spu_busy.pop(thread, None)
            if since is not None:
                fr.add(f"SPU thread {thread:08x} busy", since, tm)
        elif k == "Flip" and thread == RSX:
            flip_index += 1
        elif k == "Part" and thread == RSX:
            name = PARTS.get(key, f"part {key}")
            fr.put(f"RSX frame: {name}", flip_index, arg)
        elif k == "CatchUp":
            fr.add(f"{thread_label(thread)} waiting for the RSX to go on from a hold", tm - arg, tm)

    for thread in tuple(last):
        close_running(thread, end)
    for thread, stack in depth.items():
        if stack:
            count_call(thread, stack[0], end)
    for thread, since in waiting.items():
        finish_wait(thread, since, end)
    for (thread, key), since in rsx_open.items():
        fr.add(f"{thread_label(thread)} {RSX_WHAT.get(key, key)}", since, end)
    for key, since in task_open.values():
        fr.add(f"task {names.get(key, key)}", since, end)
        fr.count(f"task {names.get(key, key)} runs", since)
    for thread, since in spu_busy.items():
        fr.add(f"SPU thread {thread:08x} busy", since, end)

    intervals = [(flips[i + 1] - flips[i]) / 1e6 for i in range(len(flips) - 1)]
    # The RSX's thread busy: the interval less its waits (for commands, a label, a jump, a flip to be shown). In two threads
    # that is the commands' thread, and its waits for the render thread, which the trace doesn't have, are in it; the render
    # thread's work is "RSX frame: the RSX's thread's processor time".
    reader = thread_label(COMMANDS if two else RSX)
    waits = [f"{reader} {RSX_WHAT[k]}" for k in (1, 2, 3, 4)]
    busy = f"{reader} busy" + (" or waiting for the render thread" if two else "")
    for i, sums in enumerate(fr.sums):
        sums[busy] = max(flips[i + 1] - flips[i] - sum(sums[w] for w in waits), 0)
    # Count the flips in (begin, begin + 1s]. A full window reaches its
    # minimum when a flip leaves it, so each flip is a candidate beginning.
    worst = None
    j = 0
    for i, begin in enumerate(flips):
        cutoff = begin + 1_000_000_000
        if cutoff > end:
            break
        j = bisect.bisect_right(flips, cutoff, max(i + 1, j))
        n = j - bisect.bisect_right(flips, begin, i + 1, j)
        if worst is None or n < worst[0]:
            worst = (n, flip_numbers[i])
    if worst:
        print(f"flips {flip_numbers[0]} to {flip_numbers[-1]}: {len(intervals) / ((end - start) / 1e9):.1f} flips a second; the slowest second "
              f"(from flip {worst[1]}) had {worst[0]}")
    slow = [i for i, v in enumerate(intervals) if v > args.slow]
    fast = [i for i, v in enumerate(intervals) if v <= args.slow]
    print(f"{len(slow)} of {len(intervals)} flip intervals over {args.slow} ms (mean {sum(intervals[i] for i in slow) / max(len(slow), 1):.2f} ms); "
          f"the rest mean {sum(intervals[i] for i in fast) / max(len(fast), 1):.2f} ms")

    parts = set()
    for s in fr.sums:
        parts.update(s)

    def unscaled(part):
        return part.endswith(" runs") or part in ("RSX frame: draws", "RSX frame: KB written to the arenas")

    def mean(idx, part):
        return sum(fr.sums[i][part] for i in idx) / max(len(idx), 1) / (1 if unscaled(part) else 1e6)

    rows = [(p, mean(slow, p), mean(fast, p)) for p in parts]
    rows.sort(key=lambda row: (-abs(row[1] - row[2]), row[0]))
    print(f"\n{'part, per flip':<78} {'slow':>8} {'fast':>8} {'diff':>8}")
    for p, a, b in rows[:args.top]:
        unit = "" if unscaled(p) else " ms"
        print(f"{p:<78} {a:8.3f} {b:8.3f} {a - b:+8.3f}{unit}")

    print("\nwaiting for a token, by whom the tokens were held (ms over the trace):")
    for (w, h), ns in holders_time.most_common(15):
        print(f"  {thread_label(w):>16} waited while {thread_label(h):<16} held one: {ns / 1e6:9.1f}")

    print("\nthe longest calls by thread, call and first argument (ms over the trace):")
    for (t, c, a), ns in waits_by_object.most_common(25):
        print(f"  {thread_label(t):>16} {c:<36} {a:08x}: {ns / 1e6:9.1f}")

    if args.csv:
        cols = sorted(parts)
        destination = Path(args.csv)
        try:
            if destination.exists() and destination.samefile(args.trace):
                sys.exit(f"{destination}: CSV output would overwrite the input trace")
            with destination.open("w", encoding="utf-8", newline="") as f:
                writer = csv.writer(f)
                writer.writerow(("flip", "interval_ms", *cols))
                for i, s in enumerate(fr.sums):
                    writer.writerow((flip_numbers[i], f"{intervals[i]:.3f}", *(f"{s[c] / (1 if unscaled(c) else 1e6):.3f}" for c in cols)))
        except OSError as exc:
            sys.exit(f"{destination}: {exc.strerror}")


if __name__ == "__main__":
    sys.stdout.reconfigure(errors="backslashreplace")
    main()
