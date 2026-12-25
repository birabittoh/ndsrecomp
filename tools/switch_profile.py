#!/usr/bin/env python3
"""Read the profile.bin of the Switch build (runner/src/switch/profiler.cpp).

    switch_profile.py profile.bin nds_runner [--from S] [--to S]
                      [--placement free|core] [--top N] [--thread ID] [--callers]

nds_runner is the unstripped file of the same build. Percentages are of one
core: each sample carries the CPU time its thread used since the one before.
"""
import argparse
import bisect
import collections
import os
import shutil
import struct
import subprocess
import sys

NONE = 0xFFFFFFFF


def symbols(elf, demangle=True):
    nm = shutil.which("aarch64-none-elf-nm") or os.path.expanduser(
        "~/devkitpro/devkitA64/bin/aarch64-none-elf-nm")
    text = subprocess.run([nm, *(["-C"] if demangle else []), "--defined-only", elf],
                          capture_output=True, text=True, check=True).stdout
    table = []
    for line in text.splitlines():
        address, kind, name = line.split(" ", 2)
        if kind in "tTwW" and not name.startswith("$"):
            table.append((int(address, 16), name))
    table.sort()
    return [a for a, _ in table], [n for _, n in table]


def read(path):
    data = open(path, "rb").read()
    if data[:8] != b"NXPROF01":
        sys.exit("not a profile.bin")
    freq, rate = struct.unpack_from("<QQ", data, 8)
    words = memoryview(data[24:len(data) - (len(data) - 24) % 4]).cast("I")
    samples, seconds, i = [], [], 0
    while i < len(words):
        kind, size = words[i] & 0xFFFF, words[i] >> 16
        body = words[i + 1:i + 1 + size]
        i += 1 + size
        if len(body) < size:
            break
        if kind == 1:
            samples.append((body[0], body[1], body[2] | body[3] << 32,
                            tuple(body[4:])))
        elif kind == 2:
            seconds.append((body[0], body[1],
                            [body[k] | body[k + 1] << 32
                             for k in range(2, size, 2)]))
    return freq, rate, samples, seconds


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("profile")
    parser.add_argument("elf")
    parser.add_argument("--from", dest="start", type=float, default=0)
    parser.add_argument("--to", dest="end", type=float, default=1e9)
    parser.add_argument("--placement", choices=["free", "core"])
    parser.add_argument("--top", type=int, default=25)
    parser.add_argument("--thread", type=int)
    parser.add_argument("--callers", action="store_true",
                        help="also rank functions with what they call")
    args = parser.parse_args()
    freq, rate, samples, seconds = read(args.profile)
    addresses, names = symbols(args.elf)

    def name(offset):
        if offset == NONE:
            return "(outside the program)"
        at = bisect.bisect_right(addresses, offset) - 1
        return names[at] if at >= 0 else hex(offset)

    # Which seconds are asked for. A row covers the second before its time.
    wanted, last = [], None
    print("   time  place   game fps  shown fps  3D fps   emu%  present%  swap%")
    for time_ms, placement, values in seconds:
        if last and args.start * 1000 <= time_ms <= args.end * 1000:
            dt = (time_ms - last[0]) / 1000
            delta = [a - b for a, b in zip(values, last[2])]
            tick = values[0] or 1
            place = "core" if last[1] else "free"
            if not args.placement or args.placement == place:
                wanted.append((last[0], time_ms))
                print(f"{time_ms / 1000:7.1f}  {place:5}  {delta[2] / dt:8.1f} "
                      f"{delta[1] / dt:10.1f} {delta[3] / dt:7.1f} "
                      f"{100 * delta[4] / tick / dt:6.0f} "
                      f"{100 * delta[5] / tick / dt:8.0f} "
                      f"{100 * delta[9] / tick / dt:7.0f}")
        last = (time_ms, placement, values)
    if not wanted:
        sys.exit("no complete second in that range")
    starts = [w[0] for w in wanted]
    span = sum(b - a for a, b in wanted) / 1000

    def inside(time_ms):
        at = bisect.bisect_right(starts, time_ms) - 1
        return at >= 0 and time_ms < wanted[at][1]

    previous = {}
    total = collections.Counter()
    alone = collections.defaultdict(collections.Counter)
    nested = collections.defaultdict(collections.Counter)
    roots = collections.defaultdict(collections.Counter)
    for time_ms, thread, ticks, frames in samples:
        used = ticks - previous.get(thread, ticks)
        previous[thread] = ticks
        if frames:
            roots[thread].update(f for f in frames[-4:] if f != NONE)
        if used <= 0 or not frames or not inside(time_ms):
            continue
        share = 100 * used / freq / span
        total[thread] += share
        alone[thread][name(frames[0])] += share
        for function in {name(f) for f in (frames[0],) + frames[2:]}:
            nested[thread][function] += share

    print(f"\n{span:.0f} s, {rate} samples/s; CPU of one core per thread "
          f"(all: {sum(total.values()):.0f}%)")
    for thread, share in total.most_common():
        seen = []
        for offset, _ in roots[thread].most_common(12):
            text = name(offset)
            if text not in seen:
                seen.append(text)
        print(f"  thread {thread:3} {share:6.1f}%  "
              + " | ".join(t[:60] for t in seen[:4]))
    for thread, share in total.most_common():
        if args.thread is not None and thread != args.thread:
            continue
        if args.thread is None and share < 2:
            continue
        banks = sum(v for k, v in alone[thread].items()
                    if k.startswith(("dq9_", "arm9_", "arm7_", "freebios")))
        print(f"\nthread {thread}: {share:.1f}%, of it generated code {banks:.1f}%")
        for function, value in alone[thread].most_common(args.top):
            print(f"  {value:6.2f}%  {function[:110]}")
        if args.callers:
            print("  with callees:")
            for function, value in nested[thread].most_common(args.top):
                print(f"  {value:6.2f}%  {function[:110]}")


if __name__ == "__main__":
    main()
