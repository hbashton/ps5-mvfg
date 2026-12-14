#!/usr/bin/env python3
"""Guard epoll-shim's optional Capsicum FIFO probe for the PS5 SDK."""

from pathlib import Path
import sys


def replace_once(source: str, original: str, replacement: str, label: str) -> str:
    count = source.count(original)
    if count == 1:
        return source.replace(original, replacement, 1)
    if count == 0 and replacement in source:
        return source
    raise SystemExit(f"expected one {label} marker, found {count}")


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/epollfd_ctx.c")

    path = Path(sys.argv[1])
    source = path.read_text(encoding="utf-8")
    source = replace_once(
        source,
        "#if defined(__FreeBSD__)\n#include <sys/capsicum.h>\n#endif",
        """#if defined(__FreeBSD__) && defined(__has_include)
#if __has_include(<sys/capsicum.h>)
#include <sys/capsicum.h>
#define EPOLL_SHIM_HAVE_CAPSICUM 1
#endif
#endif""",
        "Capsicum include",
    )
    source = replace_once(
        source,
        "#if defined(__FreeBSD__)\nstatic void\nmodify_fifo_rights_from_capabilities(",
        "#if defined(EPOLL_SHIM_HAVE_CAPSICUM)\nstatic void\nmodify_fifo_rights_from_capabilities(",
        "Capsicum helper",
    )
    source = replace_once(
        source,
        "#if defined(__FreeBSD__)\n\t\t\t\tmodify_fifo_rights_from_capabilities(fd2_node);",
        "#if defined(EPOLL_SHIM_HAVE_CAPSICUM)\n\t\t\t\tmodify_fifo_rights_from_capabilities(fd2_node);",
        "Capsicum helper call",
    )
    if source.count("EPOLL_SHIM_HAVE_CAPSICUM") != 3:
        raise SystemExit("Capsicum compatibility patch is incomplete")
    path.write_text(source, encoding="utf-8")


if __name__ == "__main__":
    main()
