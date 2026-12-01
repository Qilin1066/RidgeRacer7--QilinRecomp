#!/usr/bin/env python3
"""Reads the trace.bin RR7_TRACE writes (ridgeracer7/src/trace.hpp) and says, flip by flip, where each thread's time went.

    python tools/frame_trace.py trace.bin [--slow MS] [--csv out.csv] [--threads N]

For every interval between two flips (the RSX's thread handing a flip on): each guest thread's time running the game's
code (holding a core token, in no call), waiting for a token (and who held the tokens meanwhile), and in each call into
the system; the RSX's waits; SPURS tasks' running time by program; an SPU thread group's busy time; the waits for the
RSX to go on from a hold. Then the flips slower than --slow (18 ms) against the rest, part by part, largest difference
first: what grows in the slow ones. Also the flips a second in the slowest one-second window.
"""
import argparse
import bisect
import collections
import heapq
import struct
import sys

KINDS = {1: "Enter", 2: "Leave", 3: "TokenTake", 4: "TokenWait", 5: "TokenGot", 6: "TokenGive", 7: "RsxWait", 8: "RsxDone", 9: "Flip",
         10: "TaskStart", 11: "TaskEnd", 12: "SpuWait", 13: "SpuWake", 14: "CatchUp", 15: "Thread", 16: "Part", 17: "Label"}
# Part's keys (trace.hpp's kPart...): the renderer's parts of the frame handed on at a flip.
PARTS = {1: "draws", 2: "renderer's draws", 3: "vertices", 4: "textures", 5: "programs found", 6: "constants", 7: "flushes",
         8: "pipelines made", 9: "KB written to the arenas", 10: "draws gathered (the RSX's own part)", 11: "the GPU's time", 12: "textures decoded",
         40: "the RSX's thread's processor time", 41: "new textures' images made", 42: "textures let go"}
for i, step in enumerate(("setup", "surfaces", "room in the batch", "textures' uploads", "texture sets", "rendering opened", "pipeline found",
                          "commands recorded")):
    PARTS[13 + i] = f"draw step: {step}"
RSX_WHAT = {1: "commands (put)", 2: "a label (semaphore acquire)", 3: "a jump", 4: "the last flip shown", 5: "the flip", 6: "clears"}
RSX = 0xFFFF0001
IMPORT = 0x80000000


def read(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"RR7TRACE":
        sys.exit(f"{path}: not an RR7_TRACE file")
    version, nnames, count, lost = struct.unpack_from("<IIQQ", data, 8)
    if version != 1:
        sys.exit(f"{path}: version {version}, this reads 1")
    at = 32
    calls, names = {}, {}
    for _ in range(nnames):
        space, key, n = struct.unpack_from("<III", data, at)
        at += 12
        text = data[at:at + n].decode("utf-8", "replace")
        at += n
        (calls if space == 0 else names)[key] = text
    body = memoryview(data)[at:at + 24 * count]

    def events():
        # In time order: the buffer is in the order events took their places, each a moment after its clock read, so a
        # thread put off between the two lands late. Held back 20 ms and merged.
        held = []
        for e in struct.iter_unpack("<QIIIHH", body):
            heapq.heappush(held, e)
            while held and held[0][0] < e[0] - 20_000_000:
                yield heapq.heappop(held)
        while held:
            yield heapq.heappop(held)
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

    def put(self, part, t, amount):
        """An amount of the frame the flip just before `t` handed on (the interval that flip ends)."""
        i = bisect.bisect_right(self.flips, t) - 2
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
    events, count, calls, names, lost = read(args.trace)
    print(f"{count} events ({lost} lost to a full buffer)")
    flips, flip_numbers = [], []
    for e in events():
        if e[4] == 9 and e[1] == RSX:
            flips.append(e[0])
            flip_numbers.append(e[3])
    if len(flips) < 3:
        sys.exit("fewer than three flips in the trace")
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

    def thread_label(t):
        if t == RSX:
            return "RSX"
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
                key0, arg0, since = stack[at]
                del stack[at:]
                if not stack:
                    waits_by_object[(thread, call_name(key0), arg0)] += tm - since
        elif k == "TokenTake":
            holding[thread] = tm
        elif k == "TokenWait":
            waiting[thread] = tm
            holding.pop(thread, None)
        elif k == "TokenGot":
            since = waiting.pop(thread, None)
            if since is not None:
                fr.add(f"{thread_label(thread)} waiting for a token" + (" (then lent)" if flags else ""), since, tm)
                for h, hs in holding.items():
                    holders_time[(thread, h)] += tm - max(since, hs)
            holding[thread] = tm
            last[thread] = tm
        elif k == "TokenGive":
            holding.pop(thread, None)
        elif k == "RsxWait":
            rsx_open[key] = tm
        elif k == "RsxDone":
            since = rsx_open.pop(key, None)
            if since is not None:
                fr.add(f"RSX {RSX_WHAT.get(key, key)}", since, tm)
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
        elif k == "Part":
            name = PARTS.get(key, f"part {key}")
            fr.put(f"RSX frame: {name}", tm, arg)
        elif k == "CatchUp":
            fr.add(f"{thread_label(thread)} waiting for the RSX to go on from a hold", tm - arg, tm)

    intervals = [(flips[i + 1] - flips[i]) / 1e6 for i in range(len(flips) - 1)]
    # The RSX's thread busy: the interval less its waits (for commands, a label, a jump, a flip to be shown).
    waits = [f"RSX {RSX_WHAT[k]}" for k in (1, 2, 3, 4)]
    for i, sums in enumerate(fr.sums):
        sums["RSX busy"] = max(flips[i + 1] - flips[i] - sum(sums[w] for w in waits), 0)
    # The slowest one-second window.
    worst = None
    j = 0
    for i in range(len(flips)):
        while j < len(flips) and flips[j] < flips[i] + 1e9:
            j += 1
        if flips[i] + 1e9 > end:
            break
        n = j - i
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

    rows = sorted(parts, key=lambda p: -(abs(mean(slow, p) - mean(fast, p))))
    print(f"\n{'part, per flip':<78} {'slow':>8} {'fast':>8} {'diff':>8}")
    for p in rows[:args.top]:
        a, b = mean(slow, p), mean(fast, p)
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
        with open(args.csv, "w") as f:
            f.write("flip,interval_ms," + ",".join(f'"{c}"' for c in cols) + "\n")
            for i, s in enumerate(fr.sums):
                f.write(f"{flip_numbers[i]},{intervals[i]:.3f}," + ",".join(f"{s[c] / (1 if unscaled(c) else 1e6):.3f}" for c in cols) + "\n")


if __name__ == "__main__":
    main()
