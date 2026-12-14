#!/usr/bin/env python3
"""Use the PS5 monotonic clock where QEMU expects CLOCK_BOOTTIME."""

from __future__ import annotations

import pathlib
import sys


MARKER = "/* GTA6-FM: PS5 has CLOCK_MONOTONIC, but no CLOCK_BOOTTIME. */"
OLD = """    /* Capture task start time relative to system boot */

    ticks_per_sec = sysconf(_SC_CLK_TCK);

    if ((ticks_per_sec > 0) && !clock_gettime(CLOCK_BOOTTIME, &bt)) {"""
NEW = """    /* Capture task start time using the PS5 monotonic runtime clock. */

    ticks_per_sec = sysconf(_SC_CLK_TCK);

    /* PS5 does not expose CLOCK_BOOTTIME; use its monotonic clock. */
    if ((ticks_per_sec > 0) && !clock_gettime(CLOCK_MONOTONIC, &bt)) {
        /* GTA6-FM: PS5 has CLOCK_MONOTONIC, but no CLOCK_BOOTTIME. */"""


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {pathlib.Path(sys.argv[0]).name} linux-user/main.c", file=sys.stderr)
        return 2

    source = pathlib.Path(sys.argv[1])
    text = source.read_text(encoding="utf-8")
    if MARKER in text:
        if text.count(MARKER) != 1 or text.count("clock_gettime(CLOCK_MONOTONIC, &bt)") != 1:
            print("partial PS5 CLOCK_BOOTTIME compatibility patch", file=sys.stderr)
            return 1
        return 0

    if text.count(OLD) != 1:
        print("unexpected pinned QEMU linux-user/main.c clock accounting block", file=sys.stderr)
        return 1

    source.write_text(text.replace(OLD, NEW, 1), encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
