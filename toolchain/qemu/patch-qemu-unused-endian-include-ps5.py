#!/usr/bin/env python3
"""Drop an unused Linux endian header unavailable in the PS5 SDK."""

from __future__ import annotations

import pathlib
import re
import sys


MARKER = "/* GTA6-FM PS5: syscall.c has no endian.h API use. */"
OLD = "#include <endian.h>"
NEW = "/* GTA6-FM PS5: syscall.c has no endian.h API use. */"
ENDIAN_APIS = (
    "htobe16", "htobe32", "htobe64", "htole16", "htole32", "htole64",
    "be16toh", "be32toh", "be64toh", "le16toh", "le32toh", "le64toh",
    "bswap_16", "bswap_32", "bswap_64", "BYTE_ORDER", "__BYTE_ORDER",
)


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {pathlib.Path(sys.argv[0]).name} linux-user/syscall.c", file=sys.stderr)
        return 2

    source = pathlib.Path(sys.argv[1])
    text = source.read_text(encoding="utf-8")
    if any(re.search(rf"\b{re.escape(api)}\b", text) for api in ENDIAN_APIS):
        print("pinned QEMU syscall.c uses endian.h APIs; refusing to remove the header", file=sys.stderr)
        return 1

    if MARKER in text:
        if text.count(MARKER) != 1 or OLD in text:
            print("partial PS5 unused-endian-header patch", file=sys.stderr)
            return 1
        return 0

    if text.count(OLD) != 1:
        print("unexpected pinned QEMU syscall.c endian include", file=sys.stderr)
        return 1

    source.write_text(text.replace(OLD, NEW, 1), encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
