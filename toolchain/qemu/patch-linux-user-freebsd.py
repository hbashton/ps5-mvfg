#!/usr/bin/env python3
"""Apply the small, version-checked QEMU FreeBSD-host enablement patch."""

from pathlib import Path
import sys


def replace_once(root: Path, relative: str, old: str, new: str) -> None:
    path = root / relative
    source = path.read_text(encoding="utf-8")
    count = source.count(old)
    if count != 1:
        raise SystemExit(f"expected one QEMU patch point in {relative}, found {count}")
    path.write_text(source.replace(old, new, 1), encoding="utf-8", newline="\n")


if len(sys.argv) != 2:
    raise SystemExit("usage: patch-linux-user-freebsd.py QEMU_SOURCE_DIR")

source_dir = Path(sys.argv[1])
replace_once(
    source_dir,
    "configure",
    '        if [ "$host_os" = linux ]; then\n            linux_user=yes',
    '        if [ "$host_os" = linux ] || [ "$host_os" = freebsd ]; then\n            linux_user=yes',
)
replace_once(
    source_dir,
    "meson.build",
    "  if target.endswith('linux-user')\n    if host_os != 'linux'\n",
    "  if target.endswith('linux-user')\n    if host_os not in ['linux', 'freebsd']\n",
)
replace_once(
    source_dir,
    "linux-user/syscall_defs.h",
    "abi_long     __unused[3];",
    "abi_long     unused_padding[3];",
)
replace_once(
    source_dir,
    "linux-user/syscall_defs.h",
    "abi_long        __unused[3];",
    "abi_long        unused_padding[3];",
)
replace_once(
    source_dir,
    "linux-user/syscall_defs.h",
    "abi_ulong  __unused[3];",
    "abi_ulong  unused_padding[3];",
)
replace_once(
    source_dir,
    "linux-user/syscall_defs.h",
    "abi_uint __unused[2];",
    "abi_uint unused_padding[2];",
)
replace_once(
    source_dir,
    "target/i386/cpu.h",
    "#if defined(TARGET_X86_64) && \\\n    defined(CONFIG_USER_ONLY) && \\\n    defined(CONFIG_LINUX)\n",
    "#if defined(TARGET_X86_64) && \\\n    defined(CONFIG_USER_ONLY) && \\\n    (defined(CONFIG_LINUX) || defined(CONFIG_FREEBSD))\n",
)
replace_once(
    source_dir,
    "gdbstub/user-target.c",
    "#ifdef CONFIG_LINUX\n#include \"linux-user/loader.h\"",
    "#if defined(CONFIG_LINUX) || defined(CONFIG_FREEBSD)\n#include \"linux-user/loader.h\"",
)
