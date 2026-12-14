#!/usr/bin/env python3
"""Use the pinned Linux UAPI event layout when the host lacks sys/inotify.h."""

from pathlib import Path
import sys


OLD = "#include <sys/inotify.h>"
NEW = """#ifdef CONFIG_LINUX
#include <sys/inotify.h>
#else
struct inotify_event {
    int32_t wd;
    uint32_t mask;
    uint32_t cookie;
    uint32_t len;
    char name[];
};
#endif
/* QEMU_PS5_INOTIFY_UAPI_TYPES */"""


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/fd-trans.c")

    path = Path(sys.argv[1])
    source = path.read_text(encoding="utf-8")
    if "QEMU_PS5_INOTIFY_UAPI_TYPES" in source:
        return

    count = source.count(OLD)
    if count == 1:
        source = source.replace(OLD, NEW, 1)
        path.write_text(source, encoding="utf-8", newline="\n")
    else:
        raise SystemExit(f"expected one QEMU inotify include, found {count}")


if __name__ == "__main__":
    main()
