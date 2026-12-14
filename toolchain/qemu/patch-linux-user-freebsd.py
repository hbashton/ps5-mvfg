#!/usr/bin/env python3
"""Apply version-checked QEMU Linux-user portability changes for FreeBSD."""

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
    "linux-user/main.c",
    "#include <linux/binfmts.h>",
    "#ifdef CONFIG_LINUX\n#include <linux/binfmts.h>\n#endif",
)
replace_once(
    source_dir,
    "linux-user/main.c",
    "#include <sys/shm.h>\n#ifdef CONFIG_LINUX\n#include <linux/binfmts.h>\n#endif",
    "#include <sys/shm.h>\n#ifdef CONFIG_FREEBSD\nextern char **environ;\n#endif\n#ifdef CONFIG_LINUX\n#include <linux/binfmts.h>\n#endif",
)
replace_once(
    source_dir,
    "linux-user/main.c",
    "ts->ts_tid = (pid_t)syscall(SYS_gettid);",
    "ts->ts_tid = qemu_get_thread_id();",
)
replace_once(
    source_dir,
    "linux-user/mmap.c",
    "#include <sys/shm.h>\n",
    """#include <sys/shm.h>
#ifdef CONFIG_FREEBSD
/* Host mmap flags that Linux-user expects but FreeBSD does not name. */
#ifndef MAP_TYPE
#define MAP_TYPE (MAP_PRIVATE | MAP_SHARED)
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE (MAP_FIXED | MAP_EXCL)
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#ifndef MREMAP_MAYMOVE
#define MREMAP_MAYMOVE 1
#endif
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 2
#endif
#endif
""",
)
replace_once(
    source_dir,
    "linux-user/mmap.c",
    """    if (flags & MAP_ANONYMOUS) {
        page_flags |= PAGE_ANON;
    }""",
    """    if (flags & MAP_ANONYMOUS) {
        page_flags |= PAGE_ANON;
    }
#if defined(CONFIG_FREEBSD) && defined(TARGET_X86_64)
    /* PAGE_TARGET_1 is unused by this x86_64 Linux-user target. */
    if ((flags & MAP_TYPE) == MAP_SHARED) {
        page_flags |= PAGE_TARGET_1;
    }
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    """#ifndef MAP_SYNC
#define MAP_SYNC 0
#endif""",
    """#ifdef CONFIG_FREEBSD
#ifndef MAP_SHARED_VALIDATE
#define MAP_SHARED_VALIDATE MAP_SHARED
#endif
#ifndef MAP_GROWSDOWN
#define MAP_GROWSDOWN 0
#endif
#ifndef MAP_DENYWRITE
#define MAP_DENYWRITE 0
#endif
#ifndef MAP_EXECUTABLE
#define MAP_EXECUTABLE 0
#endif
#ifndef MAP_LOCKED
#define MAP_LOCKED 0
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#ifndef MAP_HUGETLB
#define MAP_HUGETLB 0
#endif
#ifndef MAP_NONBLOCK
#define MAP_NONBLOCK 0
#endif
#ifndef MAP_POPULATE
#define MAP_POPULATE 0
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE (MAP_FIXED | MAP_EXCL)
#endif
#endif
#ifndef MAP_SYNC
#define MAP_SYNC 0
#endif""",
)
replace_once(
    source_dir,
    "linux-user/mmap.c",
    """abi_long target_mremap(abi_ulong old_addr, abi_ulong old_size,
                       abi_ulong new_size, unsigned long flags,
                       abi_ulong new_addr)""",
    """#ifdef CONFIG_FREEBSD
/*
 * FreeBSD has no host mremap(). Support QEMU's common private-anonymous
 * mapping cases with mmap/copy/unmap. Shared and file-backed mappings are
 * rejected rather than silently changing their backing semantics.
 */
static abi_long target_mremap_freebsd(abi_ulong old_addr, abi_ulong old_size,
                                      abi_ulong new_size, unsigned long flags,
                                      abi_ulong new_addr)
{
    abi_ulong old_len, new_len, end;
    int page_flags, prot, dontdump;
    abi_long ret;

    if ((flags & ~(MREMAP_MAYMOVE | MREMAP_FIXED)) || new_size == 0 ||
        old_size == 0 || (old_addr & ~TARGET_PAGE_MASK)) {
        errno = old_size == 0 ? ENOSYS : EINVAL;
        return -1;
    }
    if ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE)) {
        errno = EINVAL;
        return -1;
    }

    old_len = TARGET_PAGE_ALIGN(old_size);
    new_len = TARGET_PAGE_ALIGN(new_size);
    if (old_len < old_size || new_len < new_size ||
        !guest_range_valid_untagged(old_addr, old_len)) {
        errno = EINVAL;
        return -1;
    }
    end = old_addr + old_len;
    if (end < old_addr) {
        errno = EINVAL;
        return -1;
    }

    mmap_lock();
    if (!page_check_range(old_addr, old_len, PAGE_VALID | PAGE_ANON)) {
        errno = ENOSYS;
        goto fail;
    }
    page_flags = page_get_flags(old_addr);
    prot = page_flags & PAGE_RWX;
    dontdump = page_flags & PAGE_DONTDUMP;
    for (abi_ulong addr = old_addr; addr < end; addr += TARGET_PAGE_SIZE) {
        int current = page_get_flags(addr);
        if ((current & PAGE_RWX) != prot ||
            (current & PAGE_DONTDUMP) != dontdump ||
            (current & PAGE_TARGET_1)) {
            errno = ENOSYS;
            goto fail;
        }
    }

    if (new_len == old_len && !(flags & MREMAP_FIXED)) {
        mmap_unlock();
        return old_addr;
    }
    if (new_len < old_len && !(flags & MREMAP_FIXED)) {
        ret = target_munmap(old_addr + new_len, old_len - new_len);
        if (ret != 0) {
            goto fail;
        }
        mmap_unlock();
        return old_addr;
    }

    if (!(flags & MREMAP_FIXED) &&
        guest_range_valid_untagged(old_addr, new_len) &&
        page_check_range_empty(end, end + new_len - old_len - 1)) {
        ret = target_mmap(end, new_len - old_len, prot,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                          -1, 0);
        if (ret != -1) {
            if (dontdump) {
                page_set_flags(end, end + new_len - old_len - 1,
                               PAGE_DONTDUMP, 0);
            }
            mmap_unlock();
            return old_addr;
        }
    }
    if (!(flags & MREMAP_MAYMOVE)) {
        errno = ENOMEM;
        goto fail;
    }

    if (flags & MREMAP_FIXED) {
        if ((new_addr & ~TARGET_PAGE_MASK) ||
            !guest_range_valid_untagged(new_addr, new_len) ||
            (new_addr < end && old_addr < new_addr + new_len)) {
            errno = EINVAL;
            goto fail;
        }
    } else {
        new_addr = mmap_find_vma(0, new_len, TARGET_PAGE_SIZE);
        if (new_addr == (abi_ulong)-1) {
            errno = ENOMEM;
            goto fail;
        }
    }

    if (!(prot & PROT_READ)) {
        if (!(flags & MREMAP_FIXED)) {
            mmap_reserve_or_unmap(new_addr, new_len);
        }
        errno = ENOSYS;
        goto fail;
    }
    ret = target_mmap(new_addr, new_len, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (ret == -1) {
        if (!(flags & MREMAP_FIXED)) {
            mmap_reserve_or_unmap(new_addr, new_len);
        }
        goto fail;
    }

    memcpy(g2h_untagged(new_addr), g2h_untagged(old_addr),
           MIN(old_len, new_len));
    ret = target_mprotect(new_addr, new_len, prot);
    if (ret < 0) {
        target_munmap(new_addr, new_len);
        goto fail;
    }
    if (dontdump) {
        page_set_flags(new_addr, new_addr + new_len - 1, PAGE_DONTDUMP, 0);
    }
    ret = target_munmap(old_addr, old_len);
    if (ret != 0) {
        target_munmap(new_addr, new_len);
        goto fail;
    }
    mmap_unlock();
    return new_addr;

fail:
    mmap_unlock();
    return -1;
}
#endif

abi_long target_mremap(abi_ulong old_addr, abi_ulong old_size,
                       abi_ulong new_size, unsigned long flags,
                       abi_ulong new_addr)""",
)
replace_once(
    source_dir,
    "linux-user/mmap.c",
    """abi_long target_mremap(abi_ulong old_addr, abi_ulong old_size,
                       abi_ulong new_size, unsigned long flags,
                       abi_ulong new_addr)
{
    int prot;""",
    """abi_long target_mremap(abi_ulong old_addr, abi_ulong old_size,
                       abi_ulong new_size, unsigned long flags,
                       abi_ulong new_addr)
{
#ifdef CONFIG_FREEBSD
    return target_mremap_freebsd(old_addr, old_size, new_size, flags, new_addr);
#else
    int prot;""",
)
replace_once(
    source_dir,
    "linux-user/mmap.c",
    """    mmap_unlock();
    return new_addr;
}

abi_long target_madvise""",
    """    mmap_unlock();
    return new_addr;
#endif
}

abi_long target_madvise""",
)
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
    "meson.build",
    "config_host_data.set('CONFIG_EPOLL', host_os == 'linux')",
    """epoll_shim_dep = not_found
if host_os == 'freebsd'
  epoll_shim_dep = dependency('epoll-shim', required: true)
endif
config_host_data.set('CONFIG_EPOLL', host_os in ['linux', 'freebsd'])""",
)
replace_once(
    source_dir,
    "meson.build",
    """config_host_data.set('CONFIG_SIGNALFD', cc.links(osdep_prefix + '''
  #include <sys/signalfd.h>
  int main(void) { return signalfd(-1, NULL, SFD_CLOEXEC); }'''))""",
    """if host_os == 'freebsd'
  config_host_data.set('CONFIG_SIGNALFD', cc.links(osdep_prefix + '''
  #include <sys/signalfd.h>
  int main(void) { return signalfd(-1, NULL, SFD_CLOEXEC); }''', dependencies: [epoll_shim_dep]))
else
  config_host_data.set('CONFIG_SIGNALFD', cc.links(osdep_prefix + '''
  #include <sys/signalfd.h>
  int main(void) { return signalfd(-1, NULL, SFD_CLOEXEC); }'''))
endif""",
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
replace_once(
    source_dir,
    "linux-user/meson.build",
    "linux_user_ss.add(rt)\n",
    "linux_user_ss.add(rt)\nif host_os == 'freebsd'\n  linux_user_ss.add(epoll_shim_dep)\nendif\n",
)
replace_once(
    source_dir,
    "linux-user/fd-trans.c",
    "#include <linux/unistd.h>",
    "#ifdef CONFIG_LINUX\n#include <linux/unistd.h>\n#endif",
)
replace_once(
    source_dir,
    "linux-user/fd-trans.c",
    "#include <linux/audit.h>",
    """#ifdef CONFIG_LINUX
#include <linux/audit.h>
#else
#define AUDIT_USER 1005
#define AUDIT_FIRST_USER_MSG 1100
#define AUDIT_LAST_USER_MSG 1199
#define AUDIT_FIRST_USER_MSG2 2100
#define AUDIT_LAST_USER_MSG2 2999
#endif""",
)
replace_once(
    source_dir,
    "linux-user/fd-trans.c",
    "#include <linux/netlink.h>",
    """#ifdef CONFIG_LINUX
#include <linux/netlink.h>
#else
struct nlmsghdr {
    uint32_t nlmsg_len;
    uint16_t nlmsg_type;
    uint16_t nlmsg_flags;
    uint32_t nlmsg_seq;
    uint32_t nlmsg_pid;
};
struct nlmsgerr {
    int error;
    struct nlmsghdr msg;
};
#define NLMSG_ALIGNTO 4U
#define NLMSG_ALIGN(len) (((len) + NLMSG_ALIGNTO - 1) & ~(NLMSG_ALIGNTO - 1))
#define NLMSG_HDRLEN ((int)NLMSG_ALIGN(sizeof(struct nlmsghdr)))
#define NLMSG_LENGTH(len) ((len) + NLMSG_HDRLEN)
#define NLMSG_DATA(nlh) ((void *)(((char *)(nlh)) + NLMSG_HDRLEN))
#define NLMSG_NOOP 0x1
#define NLMSG_ERROR 0x2
#define NLMSG_DONE 0x3
#endif""",
)
replace_once(
    source_dir,
    "linux-user/meson.build",
    "linux_user_ss.add(epoll_shim_dep)\nendif\n",
    "linux_user_ss.add(epoll_shim_dep)\n  linux_user_ss.add(inotify)\nendif\n",
)
replace_once(
    source_dir,
    "meson.build",
    "util_ss = ss.source_set()\n",
    "util_ss = ss.source_set()\nif host_os == 'freebsd'\n  util_ss.add(epoll_shim_dep)\nendif\n",
)
replace_once(
    source_dir,
    "linux-user/elfload.c",
    '#include "qemu/osdep.h"\n#include <sys/param.h>\n',
    '#include "qemu/osdep.h"\n#include <sys/param.h>\n#if defined(CONFIG_FREEBSD) && !defined(MAP_FIXED_NOREPLACE)\n#define MAP_FIXED_NOREPLACE (MAP_FIXED | MAP_EXCL)\n#endif\n',
)
replace_once(
    source_dir,
    "linux-user/elfload.c",
    "#include <sys/prctl.h>\n#include <sys/resource.h>",
    "#ifdef CONFIG_LINUX\n#include <sys/prctl.h>\n#endif\n#include <sys/resource.h>",
)
replace_once(
    source_dir,
    "linux-user/elfload.c",
    "    if (prctl(PR_GET_DUMPABLE) == 0) {\n        return 0;\n    }",
    "#ifdef CONFIG_LINUX\n    if (prctl(PR_GET_DUMPABLE) == 0) {\n        return 0;\n    }\n#endif",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/prctl.h>",
    """#ifdef CONFIG_LINUX
#include <sys/prctl.h>
#else
/* Linux prctl() has no general FreeBSD equivalent. Keep Linux command values
 * for the guest dispatcher and report unsupported host operations as ENOSYS. */
#define PR_SET_PDEATHSIG 1
#define PR_GET_PDEATHSIG 2
#define PR_GET_DUMPABLE 3
#define PR_SET_DUMPABLE 4
#define PR_GET_UNALIGN 5
#define PR_SET_UNALIGN 6
#define PR_GET_KEEPCAPS 7
#define PR_SET_KEEPCAPS 8
#define PR_GET_FPEMU 9
#define PR_SET_FPEMU 10
#define PR_GET_FPEXC 11
#define PR_SET_FPEXC 12
#define PR_GET_TIMING 13
#define PR_SET_TIMING 14
#define PR_GET_ENDIAN 19
#define PR_SET_ENDIAN 20
#define PR_GET_SECCOMP 21
#define PR_SET_SECCOMP 22
#define PR_CAPBSET_READ 23
#define PR_CAPBSET_DROP 24
#define PR_GET_TSC 25
#define PR_SET_TSC 26
#define PR_GET_SECUREBITS 27
#define PR_SET_SECUREBITS 28
#define PR_SET_TIMERSLACK 29
#define PR_GET_TIMERSLACK 30
#define PR_MCE_KILL 33
#define PR_MCE_KILL_GET 34
#define PR_SET_MM 35
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39
#define PR_GET_TID_ADDRESS 40
#define PR_SET_THP_DISABLE 41
#define PR_GET_THP_DISABLE 42
#define PR_CAP_AMBIENT 47
#define PR_GET_SPECULATION_CTRL 52
#define PR_SET_SPECULATION_CTRL 53

static int qemu_freebsd_prctl(int option, ...)
{
    (void)option;
    errno = ENOSYS;
    return -1;
}
#define prctl qemu_freebsd_prctl
#endif""",
)
