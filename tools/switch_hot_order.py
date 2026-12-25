#!/usr/bin/env python3
"""Write a linker section order from a Switch profile (switch_profile.py).

    switch_hot_order.py profile.bin nds_runner OUT [--from S]

The functions found running, most frequent first, go together at the start of
the code, for GNU ld's --section-ordering-file: the title's 270 MB of code
otherwise spreads them over far more pages than the CPU's TLB and caches hold.
"""
import argparse
import bisect
import collections

from switch_profile import NONE, read, symbols


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("profile")
    parser.add_argument("elf")
    parser.add_argument("out")
    parser.add_argument("--from", dest="start", type=float, default=0)
    args = parser.parse_args()
    _, _, samples, _ = read(args.profile)
    addresses, names = symbols(args.elf, demangle=False)
    running, callers = collections.Counter(), collections.Counter()
    previous = {}
    for time_ms, thread, ticks, frames in samples:
        used = ticks - previous.get(thread, ticks)
        previous[thread] = ticks
        if used <= 0 or time_ms < args.start * 1000:
            continue
        for i, offset in enumerate(frames):
            at = bisect.bisect_right(addresses, offset) - 1
            if offset == NONE or at < 0:
                continue
            (callers if i else running)[names[at]] += 1
    order = [n for n, _ in running.most_common()]
    order += [n for n, _ in callers.most_common() if n not in running]
    with open(args.out, "w") as out:
        out.write("/* Written by ndsrecomp/tools/switch_hot_order.py: the "
                  "functions a profile found\n   running, together. The entry "
                  "point stays at offset 0. */\n.text : {\n  KEEP(*(.crt0))\n")
        for name in order:
            if not name.endswith("_veneer"):
                out.write(f"  *(.text.{name} .text.hot.{name})\n")
        out.write("}\n")
    print(f"{len(running)} running, {len(order)} in all")


if __name__ == "__main__":
    main()
