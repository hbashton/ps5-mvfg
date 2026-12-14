#!/usr/bin/env python3
"""Prefer native PS5 libc symbols over XPSemu fallback implementations."""

from __future__ import annotations

import pathlib
import sys


MARKER = "/* GTA6-FM: native PS5 libc implementations take precedence. */"
SYMBOLS = (
    "timegm",
    "getpwnam",
    "getpwuid",
    "getpwnam_r",
    "ppoll",
    "closefrom",
    "thr_self",
    "___mb_cur_max",
    "uselocale",
    "setgid",
    "cfmakeraw",
    "cfsetispeed",
    "cfsetospeed",
    "procctl",
    "thr_kill2",
    "getprotobyname",
    "pipe2",
    "strsignal",
    "posix_madvise",
    "nftw",
)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {pathlib.Path(sys.argv[0]).name} libc_stubs.c", file=sys.stderr)
        return 2

    source = pathlib.Path(sys.argv[1])
    text = source.read_text(encoding="utf-8")
    if MARKER in text:
        missing = [symbol for symbol in SYMBOLS if f"#pragma weak {symbol}" not in text]
        if missing:
            print(f"partial PS5 weak-symbol patch: {', '.join(missing)}", file=sys.stderr)
            return 1
        return 0

    anchor = "#include <errno.h>\n"
    if text.count(anchor) != 1:
        print("unexpected pinned XPSemu libc_stubs.c layout", file=sys.stderr)
        return 1

    declarations = "\n".join(f"#pragma weak {symbol}" for symbol in SYMBOLS)
    insertion = f"{MARKER}\n{declarations}\n\n"
    source.write_text(text.replace(anchor, insertion + anchor, 1), encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
