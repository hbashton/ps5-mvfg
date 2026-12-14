#!/usr/bin/env python3
"""Provide the small GNU/Linux libc APIs missing from the PS5 host libc."""

from __future__ import annotations

import pathlib
import sys


SYSCALL_MARKER = "/* GTA6-FM: PS5 libc lacks dprintf and Linux host-name calls. */"
SIGNAL_MARKER = "/* GTA6-FM: PS5 sigset union fallback. */"

SYSCALL_INSERTION = r'''#ifdef CONFIG_FREEBSD
/* GTA6-FM: PS5 libc lacks dprintf and Linux host-name calls. */
#include <stdarg.h>
static int qemu_freebsd_dprintf(int fd, const char *format, ...)
{
    va_list ap;
    char *buffer = NULL;
    int length;
    size_t offset = 0;

    va_start(ap, format);
    length = vasprintf(&buffer, format, ap);
    va_end(ap);
    if (length < 0) {
        return -1;
    }
    if (!buffer) {
        errno = ENOMEM;
        return -1;
    }

    while (offset < (size_t)length) {
        ssize_t written = write(fd, buffer + offset, (size_t)length - offset);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            int saved_errno = written == 0 ? EIO : errno;
            free(buffer);
            errno = saved_errno;
            return -1;
        }
        offset += (size_t)written;
    }

    free(buffer);
    return length;
}
#define dprintf qemu_freebsd_dprintf
#define sethostname(...) qemu_freebsd_unsupported_linux_syscall()
#define setdomainname(...) qemu_freebsd_unsupported_linux_syscall()
#endif
'''

SIGNAL_INSERTION = r'''#ifdef CONFIG_FREEBSD
/* GTA6-FM: PS5 sigset union fallback. */
static int qemu_freebsd_sigorset(sigset_t *destination,
                                 const sigset_t *left,
                                 const sigset_t *right)
{
    sigset_t left_copy;
    sigset_t right_copy;
    int signo;

    if (!destination || !left || !right) {
        errno = EINVAL;
        return -1;
    }
    /* QEMU sometimes uses destination == left; preserve both input sets. */
    left_copy = *left;
    right_copy = *right;
    if (sigemptyset(destination) < 0) {
        return -1;
    }
    for (signo = 1; signo < NSIG; ++signo) {
        int in_left = sigismember(&left_copy, signo);
        int in_right;

        if (in_left < 0 && errno != EINVAL) {
            return -1;
        }
        in_right = sigismember(&right_copy, signo);
        if (in_right < 0 && errno != EINVAL) {
            return -1;
        }
        if (in_left > 0 || in_right > 0) {
            if (sigaddset(destination, signo) < 0) {
                return -1;
            }
        }
    }
    return 0;
}
#define sigorset qemu_freebsd_sigorset
#endif
'''


def insert_once(path: pathlib.Path, marker: str, anchor: str, insertion: str) -> None:
    text = path.read_text(encoding="utf-8")
    if marker in text:
        if text.count(marker) != 1:
            raise SystemExit(f"duplicate PS5 compatibility marker in {path}")
        return
    if text.count(anchor) != 1:
        raise SystemExit(f"unexpected pinned QEMU patch point in {path}")
    path.write_text(text.replace(anchor, anchor + insertion, 1),
                    encoding="utf-8", newline="\n")


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {pathlib.Path(sys.argv[0]).name} QEMU_SOURCE_DIR", file=sys.stderr)
        return 2

    root = pathlib.Path(sys.argv[1])
    insert_once(
        root / "linux-user/syscall.c",
        SYSCALL_MARKER,
        "#define readahead qemu_freebsd_readahead\n",
        "\n" + SYSCALL_INSERTION,
    )
    insert_once(
        root / "linux-user/signal.c",
        SIGNAL_MARKER,
        "static uint8_t target_to_host_signal_table[TARGET_NSIG + 1];\n",
        "\n" + SIGNAL_INSERTION,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
