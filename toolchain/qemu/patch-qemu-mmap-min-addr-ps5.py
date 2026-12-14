#!/usr/bin/env python3
"""Use QEMU's page-size fallback when PS5 lacks FreeBSD's VM-layout sysctl."""

from pathlib import Path
import sys


OLD = """#elif defined(__FreeBSD__)
    int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_VM_LAYOUT, getpid() };
    struct kinfo_vm_layout info;
    size_t info_len = sizeof(info);

    mmap_min_addr =
        (sysctl(mib, ARRAY_SIZE(mib), &info, &info_len, NULL, 0) < 0
         ? qemu_real_host_page_size()
         : info.kvm_min_user_addr);"""

NEW = """#elif defined(__FreeBSD__)
#ifdef KERN_PROC_VM_LAYOUT
    int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_VM_LAYOUT, getpid() };
    struct kinfo_vm_layout info;
    size_t info_len = sizeof(info);

    mmap_min_addr =
        (sysctl(mib, ARRAY_SIZE(mib), &info, &info_len, NULL, 0) < 0
         ? qemu_real_host_page_size()
         : info.kvm_min_user_addr);
#else
    /* QEMU_PS5_MMAP_MIN_ADDR_FALLBACK */
    mmap_min_addr = qemu_real_host_page_size();
#endif"""


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(f"usage: {sys.argv[0]} path/to/mmap-min-addr.c")

    path = Path(sys.argv[1])
    source = path.read_text(encoding="utf-8")
    count = source.count(OLD)
    if count == 1:
        source = source.replace(OLD, NEW, 1)
        path.write_text(source, encoding="utf-8", newline="\n")
    elif count == 0 and "QEMU_PS5_MMAP_MIN_ADDR_FALLBACK" in source:
        return
    else:
        raise SystemExit(f"expected one QEMU mmap-min-addr patch point, found {count}")


if __name__ == "__main__":
    main()
