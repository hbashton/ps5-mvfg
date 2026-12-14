#!/usr/bin/env python3
"""Apply version-checked QEMU Linux-user portability changes for FreeBSD."""

from pathlib import Path
import re
import sys


def replace_once(root: Path, relative: str, old: str, new: str) -> None:
    path = root / relative
    source = path.read_text(encoding="utf-8")
    count = source.count(old)
    if count != 1:
        raise SystemExit(f"expected one QEMU patch point in {relative}, found {count}")
    path.write_text(source.replace(old, new, 1), encoding="utf-8", newline="\n")


def replace_all(root: Path, relative: str, old: str, new: str, expected: int) -> None:
    path = root / relative
    source = path.read_text(encoding="utf-8")
    count = source.count(old)
    if count != expected:
        raise SystemExit(
            f"expected {expected} QEMU patch points in {relative}, found {count}"
        )
    path.write_text(source.replace(old, new), encoding="utf-8", newline="\n")


def wrap_between(
    root: Path, relative: str, start: str, end: str, prefix: str, suffix: str
) -> None:
    path = root / relative
    source = path.read_text(encoding="utf-8")
    if source.count(start) != 1 or source.count(end) != 1:
        raise SystemExit(f"expected one guarded QEMU region in {relative}")
    begin = source.index(start)
    finish = source.index(end)
    if finish <= begin:
        raise SystemExit(f"invalid guarded QEMU region in {relative}")
    source = source[:begin] + prefix + source[begin:finish] + suffix + source[finish:]
    path.write_text(source, encoding="utf-8", newline="\n")


def stub_freebsd_sysv_dispatch(root: Path) -> None:
    path = root / "linux-user/syscall.c"
    source = path.read_text(encoding="utf-8")
    start = "#ifdef TARGET_NR_ipc\n    case TARGET_NR_ipc:"
    end = "#ifdef TARGET_NR_shmdt\n    case TARGET_NR_shmdt:\n        return target_shmdt(arg1);\n#endif"
    if source.count(start) != 1 or source.count(end) != 1:
        raise SystemExit("expected one QEMU SysV IPC dispatch block")
    begin = source.index(start)
    finish = source.index(end) + len(end)
    if finish <= begin:
        raise SystemExit("invalid QEMU SysV IPC dispatch block")
    original = source[begin:finish]
    stubs = """#ifdef CONFIG_FREEBSD
#ifdef TARGET_NR_ipc
    case TARGET_NR_ipc:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_semget
    case TARGET_NR_semget:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_semop
    case TARGET_NR_semop:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_semtimedop
    case TARGET_NR_semtimedop:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_semtimedop_time64
    case TARGET_NR_semtimedop_time64:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_semctl
    case TARGET_NR_semctl:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_msgctl
    case TARGET_NR_msgctl:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_msgget
    case TARGET_NR_msgget:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_msgrcv
    case TARGET_NR_msgrcv:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_msgsnd
    case TARGET_NR_msgsnd:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_shmget
    case TARGET_NR_shmget:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_shmctl
    case TARGET_NR_shmctl:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_shmat
    case TARGET_NR_shmat:
        return -TARGET_ENOSYS;
#endif
#ifdef TARGET_NR_shmdt
    case TARGET_NR_shmdt:
        return -TARGET_ENOSYS;
#endif
#else
"""
    replacement = stubs + original + "\n#endif /* CONFIG_FREEBSD */"
    source = source[:begin] + replacement + source[finish:]
    path.write_text(source, encoding="utf-8", newline="\n")


if len(sys.argv) != 2:
    raise SystemExit("usage: patch-linux-user-freebsd.py QEMU_SOURCE_DIR")

source_dir = Path(sys.argv[1])
replace_once(
    source_dir,
    "configure",
    'cross_compile="no"',
    'cross_compile="${QEMU_CROSS_COMPILE-no}"',
)
replace_once(
    source_dir,
    "configure",
    '  echo "[properties]" >> $cross',
    '''  echo "[properties]" >> $cross
  if test "$cross_compile" = "yes"; then
    echo "needs_exe_wrapper = true" >> $cross
  fi''',
)
replace_once(
    source_dir,
    "linux-user/uname.c",
    "#ifdef _GNU_SOURCE\n  COPY_UTSNAME_FIELD(buf->domainname, uts_buf.domainname);\n#endif",
    """#ifdef _GNU_SOURCE
#ifdef CONFIG_FREEBSD
  /* FreeBSD's utsname has no domainname member; Linux guests see an empty one. */
  {
      char domainname[sizeof(buf->domainname)] = {0};
      COPY_UTSNAME_FIELD(buf->domainname, domainname);
  }
#else
  COPY_UTSNAME_FIELD(buf->domainname, uts_buf.domainname);
#endif
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/fsuid.h>",
    """#ifdef CONFIG_FREEBSD
/* FreeBSD has no per-filesystem UID/GID; keep the process identity unchanged. */
static uid_t setfsuid(uid_t uid) { (void)uid; return geteuid(); }
static gid_t setfsgid(gid_t gid) { (void)gid; return getegid(); }
#else
#include <sys/fsuid.h>
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/personality.h>",
    """#ifdef CONFIG_FREEBSD
/* QEMU cannot change the host process execution domain on FreeBSD. */
static int personality(unsigned long persona) { (void)persona; return 0; }
#else
#include <sys/personality.h>
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include \"uname.h\"",
    """#include "uname.h"
#ifdef CONFIG_FREEBSD
/* Bridge POSIX timers and stub Linux-only host calls unavailable on FreeBSD. */
static int qemu_freebsd_unsupported_linux_syscall(void)
{
    errno = ENOSYS;
    return -1;
}
#define vhangup(...) qemu_freebsd_unsupported_linux_syscall()
#define splice(...) qemu_freebsd_unsupported_linux_syscall()
#define tee(...) qemu_freebsd_unsupported_linux_syscall()
#define vmsplice(...) qemu_freebsd_unsupported_linux_syscall()
#include <sys/syscall.h>
#include <sys/umtx.h>
struct qemu_freebsd_timer {
    int kernel_id;
};
static int qemu_freebsd_timer_create(clockid_t clock_id,
                                     struct sigevent *event,
                                     timer_t *timer_id)
{
    struct qemu_freebsd_timer *timer;
    int ret;
    if (!timer_id) {
        errno = EFAULT;
        return -1;
    }
    if (event && event->sigev_notify != SIGEV_NONE &&
        event->sigev_notify != SIGEV_SIGNAL) {
        errno = ENOSYS;
        return -1;
    }
    timer = malloc(sizeof(*timer));
    if (!timer) {
        errno = EAGAIN;
        return -1;
    }
    ret = syscall(SYS_ktimer_create, clock_id, event, &timer->kernel_id);
    if (ret < 0) {
        free(timer);
        return ret;
    }
    *timer_id = (timer_t)timer;
    return ret;
}
static int qemu_freebsd_timer_delete(timer_t timer_id)
{
    struct qemu_freebsd_timer *timer = (struct qemu_freebsd_timer *)timer_id;
    int ret;
    if (!timer) {
        errno = EINVAL;
        return -1;
    }
    ret = syscall(SYS_ktimer_delete, timer->kernel_id);
    free(timer);
    return ret;
}
static int qemu_freebsd_timer_settime(timer_t timer_id, int flags,
                                      const struct itimerspec *new_value,
                                      struct itimerspec *old_value)
{
    struct qemu_freebsd_timer *timer = (struct qemu_freebsd_timer *)timer_id;
    if (!timer) {
        errno = EINVAL;
        return -1;
    }
    return syscall(SYS_ktimer_settime, timer->kernel_id, flags,
                   new_value, old_value);
}
static int qemu_freebsd_timer_gettime(timer_t timer_id,
                                     struct itimerspec *value)
{
    struct qemu_freebsd_timer *timer = (struct qemu_freebsd_timer *)timer_id;
    if (!timer) {
        errno = EINVAL;
        return -1;
    }
    return syscall(SYS_ktimer_gettime, timer->kernel_id, value);
}
static int qemu_freebsd_timer_getoverrun(timer_t timer_id)
{
    struct qemu_freebsd_timer *timer = (struct qemu_freebsd_timer *)timer_id;
    if (!timer) {
        errno = EINVAL;
        return -1;
    }
    return syscall(SYS_ktimer_getoverrun, timer->kernel_id);
}
#define timer_create qemu_freebsd_timer_create
#define timer_delete qemu_freebsd_timer_delete
#define timer_settime qemu_freebsd_timer_settime
#define timer_gettime qemu_freebsd_timer_gettime
#define timer_getoverrun qemu_freebsd_timer_getoverrun
static int qemu_freebsd_umount2(const char *path, int flags)
{
    (void)path;
    (void)flags;
    errno = ENOSYS;
    return -1;
}
#define umount2 qemu_freebsd_umount2
static int qemu_freebsd_readahead(int fd, off_t offset, size_t count)
{
#ifdef POSIX_FADV_WILLNEED
    int err = posix_fadvise(fd, offset, count, POSIX_FADV_WILLNEED);
    if (err) {
        errno = err;
        return -1;
    }
    return 0;
#else
    (void)fd;
    (void)offset;
    (void)count;
    errno = ENOSYS;
    return -1;
#endif
}
#define readahead qemu_freebsd_readahead
#define QEMU_HOST_STATFS_FSID0(s) ((s).f_fsid.val[0])
#define QEMU_HOST_STATFS_FSID1(s) ((s).f_fsid.val[1])
#define QEMU_HOST_STATFS_NAMELEN(s) ((s).f_namemax)
#define QEMU_HOST_STATFS_FRSIZE(s) ((s).f_bsize)
#else
#define QEMU_HOST_STATFS_FSID0(s) ((s).f_fsid.__val[0])
#define QEMU_HOST_STATFS_FSID1(s) ((s).f_fsid.__val[1])
#define QEMU_HOST_STATFS_NAMELEN(s) ((s).f_namelen)
#define QEMU_HOST_STATFS_FRSIZE(s) ((s).f_frsize)
#endif""",
)
def patch_freebsd_raw_syscalls(root: Path) -> None:
    """Keep QEMU's libc syscall wrappers on the FreeBSD host ABI."""
    path = root / "linux-user/syscall.c"
    source = path.read_text(encoding="utf-8")
    marker = "/* QEMU_FREEBSD_RAW_SYSCALL_HOST_NUMBERS */"
    if marker in source:
        raise SystemExit("FreeBSD raw syscall mapping already applied")

    raw_names = [
        "sys_gettid", "sys_getdents", "sys_getdents64", "_llseek",
        "sys_rt_sigqueueinfo", "sys_rt_tgsigqueueinfo", "sys_syslog",
        "exit_group", "sys_close_range", "sys_futex", "sys_futex_time64",
        "pidfd_open", "pidfd_send_signal", "pidfd_getfd",
        "sys_sched_getaffinity", "sys_sched_setaffinity", "sys_sched_getattr",
        "sys_sched_setattr", "sys_sched_getscheduler", "sys_sched_setscheduler",
        "sys_sched_getparam", "sys_sched_setparam", "sys_getcpu", "reboot",
        "capget", "capset", "ioprio_get", "ioprio_set", "getrandom", "kcmp",
        "sys_statx", "membarrier", "sys_getcwd1", "sys_utimensat",
        "sys_renameat2", "sys_prlimit64", "sys_setuid", "sys_setgid",
        "sys_setresuid", "sys_setresgid", "sys_setgroups", "sys_setreuid",
        "sys_setregid", "pivot_root", "sys_open_tree", "sys_move_mount",
        "sys_mount_setattr", "sys_fsopen", "sys_fsconfig", "sys_fsmount",
        "sys_fspick", "qemu_guest_reboot", "qemu_guest_kcmp",
    ]
    mapping_lines = [
        "#ifdef CONFIG_FREEBSD",
        f"{marker}",
        "/* Never feed Linux __NR values to the FreeBSD syscall() interface. */",
        "#define QEMU_FREEBSD_RAW_SYSCALL_NR(name) QEMU_FREEBSD_RAW_SYSCALL_NR_##name",
        "#define QEMU_FREEBSD_RAW_SYSCALL_NR_UNSUPPORTED (-1L)",
    ]
    for name in raw_names:
        if name == "exit_group":
            mapping_lines.extend([
                "#ifdef SYS_exit",
                "#define QEMU_FREEBSD_RAW_SYSCALL_NR_exit_group SYS_exit",
                "#else",
                "#define QEMU_FREEBSD_RAW_SYSCALL_NR_exit_group QEMU_FREEBSD_RAW_SYSCALL_NR_UNSUPPORTED",
                "#endif",
            ])
        else:
            mapping_lines.append(
                f"#define QEMU_FREEBSD_RAW_SYSCALL_NR_{name} "
                "QEMU_FREEBSD_RAW_SYSCALL_NR_UNSUPPORTED"
            )
    mapping_lines.extend([
        "#else",
        "#define QEMU_FREEBSD_RAW_SYSCALL_NR(name) __NR_##name",
        "#define QEMU_FREEBSD_RAW_SYSCALL_NR_UNSUPPORTED (-1L)",
        "#endif",
        "",
    ])
    mapping = "\n".join(mapping_lines)

    anchor = "#define _syscall0(type,name)\t\t\\\n"
    if source.count(anchor) != 1:
        raise SystemExit("expected one QEMU raw syscall macro block")
    source = source.replace(anchor, mapping + anchor, 1)

    linux_nr = "return syscall(__NR_##name"
    if source.count(linux_nr) != 7:
        raise SystemExit(
            f"expected seven QEMU raw syscall number expansions, found {source.count(linux_nr)}"
        )
    raw_call = (
        "long qemu_freebsd_syscall_nr = QEMU_FREEBSD_RAW_SYSCALL_NR(name); \\\n"
        "\tif (qemu_freebsd_syscall_nr == QEMU_FREEBSD_RAW_SYSCALL_NR_UNSUPPORTED) { \\\n"
        "\t\terrno = ENOSYS; \\\n"
        "\t\treturn -1; \\\n"
        "\t} \\\n"
        "\treturn syscall(qemu_freebsd_syscall_nr"
    )
    source = source.replace(linux_nr, raw_call)

    calls = []
    for match in re.finditer(
        r"(?<![A-Za-z0-9])_syscall[0-6]\s*\(\s*[^,]+,\s*([A-Za-z_][A-Za-z0-9_]*)",
        source,
    ):
        line_start = source.rfind("\n", 0, match.start()) + 1
        if source[line_start:match.start()].lstrip().startswith("#define"):
            continue
        calls.append(match.group(1))
    missing = sorted(set(calls) - set(raw_names))
    if missing:
        raise SystemExit(f"unmapped QEMU raw syscall wrappers: {', '.join(missing)}")

    gettid = "#define __NR_sys_gettid __NR_gettid\n_syscall0(int, sys_gettid)"
    gettid_freebsd = """#ifdef CONFIG_FREEBSD
static int sys_gettid(void)
{
    return qemu_get_thread_id();
}
#else
#define __NR_sys_gettid __NR_gettid
_syscall0(int, sys_gettid)
#endif"""
    if source.count(gettid) != 1:
        raise SystemExit("expected one QEMU gettid wrapper")
    source = source.replace(gettid, gettid_freebsd, 1)

    getdents = """#if defined(TARGET_NR_getdents) && defined(EMULATE_GETDENTS_WITH_GETDENTS)
_syscall3(int, sys_getdents, unsigned int, fd, struct linux_dirent *, dirp, unsigned int, count);
#endif
#if (defined(TARGET_NR_getdents) && \\
      !defined(EMULATE_GETDENTS_WITH_GETDENTS)) || \\
    (defined(TARGET_NR_getdents64) && defined(__NR_getdents64))
_syscall3(int, sys_getdents64, unsigned int, fd, struct linux_dirent64 *, dirp, unsigned int, count);
#endif"""
    getdents_freebsd = r'''#ifdef CONFIG_FREEBSD
#include <dirent.h>
static int qemu_freebsd_getdents(int fd, void *output, unsigned int count,
                                 bool wide)
{
    const size_t capacity = count > 64 * 1024 ? 64 * 1024 : count;
    const size_t native_capacity = capacity / 2;
    const size_t name_offset = wide ? 19 : 2 * sizeof(unsigned long) + sizeof(uint16_t);
    const size_t alignment = wide ? sizeof(uint64_t) : sizeof(unsigned long);
    char *native_entries;
    size_t native_offset = 0;
    size_t output_offset = 0;
    long base_offset = 0;
    ssize_t native_bytes;

    if (count == 0) {
        return 0;
    }
    if (!output) {
        errno = EFAULT;
        return -1;
    }
    /* The PS5 SDK exposes FreeBSD 11 dirents (8-byte header, 4-byte
     * alignment), which can expand by up to 2x as Linux dirent64 records.
     * Bound the native read so every returned record fits without rewinding
     * a directory whose offsets may be opaque (for example, NFS cookies).
     */
    if (native_capacity < 12) {
        errno = EINVAL;
        return -1;
    }
    native_entries = malloc(native_capacity);
    if (!native_entries) {
        return -1;
    }
    native_bytes = getdirentries(fd, native_entries, (int)native_capacity,
                                 &base_offset);
    if (native_bytes < 0) {
        int saved_errno = errno;
        free(native_entries);
        errno = saved_errno;
        return -1;
    }
    if ((size_t)native_bytes > native_capacity) {
        free(native_entries);
        errno = EIO;
        return -1;
    }

    while (native_offset < (size_t)native_bytes) {
        const size_t remaining = (size_t)native_bytes - native_offset;
        const struct dirent *entry;
        size_t name_room;
        size_t name_length;
        size_t record_length;
        char *record;
        uint16_t record_length_16;
        uint64_t inode_64;
        int64_t offset_64;

        if (remaining < offsetof(struct dirent, d_name)) {
            free(native_entries);
            errno = EIO;
            return -1;
        }
        entry = (const struct dirent *)(native_entries + native_offset);
        name_room = entry->d_reclen > offsetof(struct dirent, d_name)
            ? entry->d_reclen - offsetof(struct dirent, d_name) : 0;
        name_length = entry->d_namlen;
        if (entry->d_reclen < offsetof(struct dirent, d_name) + 1 ||
            entry->d_reclen % sizeof(uint32_t) != 0 ||
            entry->d_reclen > remaining ||
            name_length == 0 ||
            name_length >= sizeof(entry->d_name) ||
            name_length >= name_room || entry->d_name[name_length] != '\0') {
            free(native_entries);
            errno = EIO;
            return -1;
        }

        record_length = name_offset + name_length + (wide ? 1 : 2);
        record_length = (record_length + alignment - 1) & ~(alignment - 1);
        if (record_length > UINT16_MAX || record_length > capacity - output_offset) {
            free(native_entries);
            errno = EIO;
            return -1;
        }

        record = (char *)output + output_offset;
        memset(record, 0, record_length);
        record_length_16 = (uint16_t)record_length;
        inode_64 = (uint64_t)entry->d_fileno;
        /* The PS5 SDK's FreeBSD 11 dirent has no per-entry offset. Preserve
         * the valid block cookie from getdirentries; enumeration itself is
         * ordered and independent of this opaque Linux d_off value.
         */
        offset_64 = (int64_t)base_offset;
        if (wide) {
            memcpy(record, &inode_64, sizeof(inode_64));
            memcpy(record + 8, &offset_64, sizeof(offset_64));
            memcpy(record + 16, &record_length_16, sizeof(record_length_16));
            record[18] = (char)entry->d_type;
        } else {
            const unsigned long inode = (unsigned long)entry->d_fileno;
            const unsigned long offset = (unsigned long)offset_64;
            memcpy(record, &inode, sizeof(inode));
            memcpy(record + sizeof(inode), &offset, sizeof(offset));
            memcpy(record + 2 * sizeof(inode), &record_length_16,
                   sizeof(record_length_16));
            record[record_length - 1] = (char)entry->d_type;
        }
        memcpy(record + name_offset, entry->d_name, name_length + 1);
        output_offset += record_length;
        native_offset += entry->d_reclen;
    }

    free(native_entries);
    return (int)output_offset;
}
#endif

#if defined(TARGET_NR_getdents) && defined(EMULATE_GETDENTS_WITH_GETDENTS)
#ifdef CONFIG_FREEBSD
static int sys_getdents(unsigned int fd, struct linux_dirent *dirp,
                        unsigned int count)
{
    return qemu_freebsd_getdents((int)fd, dirp, count, false);
}
#else
_syscall3(int, sys_getdents, unsigned int, fd, struct linux_dirent *, dirp, unsigned int, count);
#endif
#endif
#if (defined(TARGET_NR_getdents) && \
      !defined(EMULATE_GETDENTS_WITH_GETDENTS)) || \
    (defined(TARGET_NR_getdents64) && defined(__NR_getdents64))
#ifdef CONFIG_FREEBSD
static int sys_getdents64(unsigned int fd, struct linux_dirent64 *dirp,
                          unsigned int count)
{
    return qemu_freebsd_getdents((int)fd, dirp, count, true);
}
#else
_syscall3(int, sys_getdents64, unsigned int, fd, struct linux_dirent64 *, dirp, unsigned int, count);
#endif
#endif'''
    if source.count(getdents) != 1:
        raise SystemExit("expected one QEMU getdents wrapper block")
    source = source.replace(getdents, getdents_freebsd, 1)

    getrandom = """#if defined(TARGET_NR_getrandom) && defined(__NR_getrandom)
_syscall3(int, getrandom, void *, buf, size_t, buflen, unsigned int, flags)
#endif"""
    getrandom_freebsd = r'''#if defined(TARGET_NR_getrandom) && defined(__NR_getrandom)
#ifdef CONFIG_FREEBSD
static int getrandom(void *buf, size_t buflen, unsigned int flags)
{
    const unsigned int flag_random = 0x2;
    const unsigned int flag_insecure = 0x4;

    if ((flags & ~0x7U) != 0 ||
        ((flags & flag_random) != 0 && (flags & flag_insecure) != 0)) {
        errno = EINVAL;
        return -1;
    }
    if (buflen == 0) {
        return 0;
    }
    if (flags & flag_random) {
        if (buflen > 512) {
            buflen = 512;
        }
    } else if (buflen > 32 * 1024 * 1024) {
        buflen = 32 * 1024 * 1024;
    }

    /* The PS5 SDK has arc4random_buf but no getrandom syscall. */
    arc4random_buf(buf, buflen);
    return (int)buflen;
}
#else
_syscall3(int, getrandom, void *, buf, size_t, buflen, unsigned int, flags)
#endif
#endif'''
    if source.count(getrandom) != 1:
        raise SystemExit("expected one QEMU getrandom wrapper")
    source = source.replace(getrandom, getrandom_freebsd, 1)

    getcwd = "_syscall2(int, sys_getcwd1, char *, buf, size_t, size)"
    getcwd_adapter = """#ifdef CONFIG_FREEBSD
static int sys_getcwd1(char *buf, size_t size)
{
    if (!getcwd(buf, size)) {
        return -1;
    }
    return (int)strlen(buf) + 1;
}
#else
_syscall2(int, sys_getcwd1, char *, buf, size_t, size)
#endif"""
    if source.count(getcwd) != 1:
        raise SystemExit("expected one QEMU getcwd wrapper")
    source = source.replace(getcwd, getcwd_adapter, 1)

    source = source.replace(
        "#if defined(__NR_utimensat)\n#define __NR_sys_utimensat __NR_utimensat\n_syscall4(int,sys_utimensat,int,dirfd,const char *,pathname,",
        "#if defined(__NR_utimensat) && !defined(CONFIG_FREEBSD)\n#define __NR_sys_utimensat __NR_utimensat\n_syscall4(int,sys_utimensat,int,dirfd,const char *,pathname,",
        1,
    )
    source = source.replace(
        "#if defined(__NR_renameat2)\n#define __NR_sys_renameat2 __NR_renameat2\n_syscall5(int, sys_renameat2,",
        "#if defined(__NR_renameat2) && !defined(CONFIG_FREEBSD)\n#define __NR_sys_renameat2 __NR_renameat2\n_syscall5(int, sys_renameat2,",
        1,
    )

    source = source.replace(
        "#if HOST_LONG_BITS == 64\n#if defined(__NR_futex)\n    /* always a 64-bit time_t, it doesn't define _time64 version  */\n    return sys_futex(uaddr, op, val, timeout, uaddr2, val3);",
        "#if HOST_LONG_BITS == 64\n#if defined(__NR_futex)\n#ifdef CONFIG_FREEBSD\n    return safe_futex(uaddr, op, val, timeout, uaddr2, val3);\n#else\n    /* always a 64-bit time_t, it doesn't define _time64 version  */\n    return sys_futex(uaddr, op, val, timeout, uaddr2, val3);\n#endif",
        1,
    )
    source = source.replace(
        "#if defined(__NR_futex_time64)\n    if (sizeof(timeout->tv_sec) == 8) {\n        /* _time64 function on 32bit arch */\n        return sys_futex_time64(uaddr, op, val, timeout, uaddr2, val3);\n    }",
        "#if defined(__NR_futex_time64)\n#ifndef CONFIG_FREEBSD\n    if (sizeof(timeout->tv_sec) == 8) {\n        /* _time64 function on 32bit arch */\n        return sys_futex_time64(uaddr, op, val, timeout, uaddr2, val3);\n    }\n#endif",
        1,
    )
    source = source.replace(
        "#if defined(__NR_futex)\n    /* old function on 32bit arch */\n    return sys_futex(uaddr, op, val, timeout, uaddr2, val3);\n#endif",
        "#if defined(__NR_futex)\n#ifdef CONFIG_FREEBSD\n    return safe_futex(uaddr, op, val, timeout, uaddr2, val3);\n#else\n    /* old function on 32bit arch */\n    return sys_futex(uaddr, op, val, timeout, uaddr2, val3);\n#endif\n#endif",
        1,
    )

    path.write_text(source, encoding="utf-8", newline="\n")


def patch_freebsd_safe_syscalls(root: Path) -> None:
    """Translate QEMU's Linux-numbered safe syscalls to the FreeBSD ABI."""
    path = root / "linux-user/syscall.c"
    source = path.read_text(encoding="utf-8")
    marker = "/* QEMU_FREEBSD_SAFE_SYSCALL_HOST_NUMBERS */"
    if marker in source:
        raise SystemExit("FreeBSD safe syscall mapping already applied")

    anchor = "#define safe_syscall0(type, name) \\\n"
    if source.count(anchor) != 1:
        raise SystemExit("expected one QEMU safe syscall macro block")

    mapping = r'''#ifdef CONFIG_FREEBSD
/* QEMU_FREEBSD_SAFE_SYSCALL_HOST_NUMBERS */
/* safe_syscall enters the native kernel directly, so Linux __NR values are
 * wrong here. Use FreeBSD SYS_* values for ABI-compatible calls and return
 * ENOSYS for calls that require a dedicated adapter. */
#define QEMU_SAFE_SYSCALL_NR(name) QEMU_SAFE_SYSCALL_NR_##name
#define QEMU_SAFE_SYSCALL_NR_UNSUPPORTED (-1L)
#define QEMU_SAFE_SYSCALL_NR_read SYS_read
#define QEMU_SAFE_SYSCALL_NR_write SYS_write
#define QEMU_SAFE_SYSCALL_NR_openat SYS_openat
#define QEMU_SAFE_SYSCALL_NR_openat2 QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_wait4 SYS_wait4
#define QEMU_SAFE_SYSCALL_NR_waitid QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_execve SYS_execve
#define QEMU_SAFE_SYSCALL_NR_execveat QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_pselect6 SYS_pselect
#define QEMU_SAFE_SYSCALL_NR_ppoll SYS_ppoll
#define QEMU_SAFE_SYSCALL_NR_epoll_pwait QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_epoll_pwait2 QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_futex QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_futex_time64 QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_rt_sigsuspend SYS_sigsuspend
#define QEMU_SAFE_SYSCALL_NR_kill SYS_kill
#define QEMU_SAFE_SYSCALL_NR_tkill SYS_thr_kill
#define QEMU_SAFE_SYSCALL_NR_tgkill SYS_thr_kill2
#define QEMU_SAFE_SYSCALL_NR_readv SYS_readv
#define QEMU_SAFE_SYSCALL_NR_writev SYS_writev
#define QEMU_SAFE_SYSCALL_NR_preadv SYS_preadv
#define QEMU_SAFE_SYSCALL_NR_pwritev SYS_pwritev
#define QEMU_SAFE_SYSCALL_NR_preadv2 QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_pwritev2 QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_connect SYS_connect
#define QEMU_SAFE_SYSCALL_NR_sendto SYS_sendto
#define QEMU_SAFE_SYSCALL_NR_recvfrom SYS_recvfrom
#define QEMU_SAFE_SYSCALL_NR_sendmsg SYS_sendmsg
#define QEMU_SAFE_SYSCALL_NR_recvmsg SYS_recvmsg
#define QEMU_SAFE_SYSCALL_NR_flock SYS_flock
#define QEMU_SAFE_SYSCALL_NR_rt_sigtimedwait SYS_sigtimedwait
#define QEMU_SAFE_SYSCALL_NR_accept4 SYS_accept4
#define QEMU_SAFE_SYSCALL_NR_nanosleep SYS_nanosleep
#define QEMU_SAFE_SYSCALL_NR_clock_nanosleep SYS_clock_nanosleep
#define QEMU_SAFE_SYSCALL_NR_ipc QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_msgsnd QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_msgrcv QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_semtimedop QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_mq_timedsend QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_mq_timedreceive QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#ifdef SYS_copy_file_range
#define QEMU_SAFE_SYSCALL_NR_copy_file_range SYS_copy_file_range
#else
#define QEMU_SAFE_SYSCALL_NR_copy_file_range QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#endif
#define QEMU_SAFE_SYSCALL_NR_fchmodat2 QEMU_SAFE_SYSCALL_NR_UNSUPPORTED
#define QEMU_SAFE_SYSCALL_NR_ioctl SYS_ioctl
#define QEMU_SAFE_SYSCALL_NR_fcntl SYS_fcntl
#else
#define QEMU_SAFE_SYSCALL_NR(name) __NR_##name
#define QEMU_SAFE_SYSCALL_NR_UNSUPPORTED (-1L)
#endif

'''
    source = source.replace(anchor, mapping + anchor, 1)

    linux_nr = "return safe_syscall(__NR_##name"
    if source.count(linux_nr) != 7:
        raise SystemExit(
            f"expected seven QEMU safe syscall number expansions, found {source.count(linux_nr)}"
        )
    safe_call = (
        "long qemu_freebsd_syscall_nr = QEMU_SAFE_SYSCALL_NR(name); \\\n"
        "    if (qemu_freebsd_syscall_nr == QEMU_SAFE_SYSCALL_NR_UNSUPPORTED) { \\\n"
        "        errno = ENOSYS; \\\n"
        "        return -1; \\\n"
        "    } \\\n"
        "    return safe_syscall(qemu_freebsd_syscall_nr"
    )
    source = source.replace(linux_nr, safe_call)

    pselect = r'''safe_syscall6(int, pselect6, int, nfds, fd_set *, readfds, fd_set *, writefds, \
              fd_set *, exceptfds, struct timespec *, timeout, void *, sig)'''
    pselect_adapter = r'''#ifdef CONFIG_FREEBSD
static int safe_pselect6(int nfds, fd_set *readfds, fd_set *writefds,
                         fd_set *exceptfds, struct timespec *timeout, void *sig)
{
    sigset_t *set = NULL;
    if (sig) {
        memcpy(&set, sig, sizeof(set));
    }
    return safe_syscall(SYS_pselect, nfds, readfds, writefds, exceptfds,
                        timeout, set);
}
#else
''' + pselect + r'''
#endif'''
    if source.count(pselect) != 1:
        raise SystemExit("expected one QEMU pselect6 safe wrapper")
    source = source.replace(pselect, pselect_adapter, 1)

    epoll = r'''safe_syscall6(int, epoll_pwait, int, epfd, struct epoll_event *, events,
              int, maxevents, int, timeout,
              const sigset_t *, sigmask, size_t, sigsetsize)
safe_syscall6(int, epoll_pwait2, int, epfd, struct epoll_event *, events,
              int, maxevents, struct timespec *, timeout_ts,
              const sigset_t *, sigmask, size_t, sigsetsize)'''
    epoll_adapter = r'''#ifdef CONFIG_FREEBSD
static bool qemu_freebsd_guest_signal_pending(void)
{
    return qatomic_read(&get_task_state(thread_cpu)->signal_pending) != 0;
}

/* epoll-shim blocks inside libc, outside QEMU's safe-syscall signal window.
 * Poll in bounded slices so a signal arriving just before epoll_wait cannot
 * leave the guest syscall asleep indefinitely.
 */
static int qemu_freebsd_epoll_wait(int epfd, struct epoll_event *events,
                                   int maxevents, int timeout)
{
    struct timespec deadline = {0};
    bool finite = timeout >= 0;

    if (timeout > 0) {
        if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) {
            return -1;
        }
        deadline.tv_sec += timeout / 1000;
        deadline.tv_nsec += (long)(timeout % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
    }

    for (;;) {
        int wait_ms = 50;
        int ret;

        if (qemu_freebsd_guest_signal_pending()) {
            errno = QEMU_ERESTARTSYS;
            return -1;
        }
        if (timeout == 0) {
            wait_ms = 0;
        } else if (finite) {
            struct timespec now;
            int64_t remaining_ns;
            uint64_t remaining_ms;

            if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
                return -1;
            }
            remaining_ns = (int64_t)(deadline.tv_sec - now.tv_sec) *
                           1000000000LL + deadline.tv_nsec - now.tv_nsec;
            if (remaining_ns <= 0) {
                return 0;
            }
            remaining_ms = ((uint64_t)remaining_ns + 999999ULL) / 1000000ULL;
            wait_ms = remaining_ms < 50 ? (int)remaining_ms : 50;
        }

        ret = epoll_wait(epfd, events, maxevents, wait_ms);
        if (ret != 0) {
            if (ret < 0 && errno == EINTR &&
                qemu_freebsd_guest_signal_pending()) {
                errno = QEMU_ERESTARTSYS;
            }
            return ret;
        }
        if (qemu_freebsd_guest_signal_pending()) {
            errno = QEMU_ERESTARTSYS;
            return -1;
        }
        if (timeout == 0) {
            return 0;
        }
    }
}

static int safe_epoll_pwait(int epfd, struct epoll_event *events, int maxevents,
                            int timeout, const sigset_t *sigmask,
                            size_t sigsetsize)
{
    if (sigmask) {
        errno = ENOSYS;
        return -1;
    }
    (void)sigsetsize;
    return qemu_freebsd_epoll_wait(epfd, events, maxevents, timeout);
}

static int safe_epoll_pwait2(int epfd, struct epoll_event *events,
                             int maxevents, struct timespec *timeout_ts,
                             const sigset_t *sigmask, size_t sigsetsize)
{
    int timeout_ms = -1;
    uint64_t timeout_ns;
    if (sigmask) {
        errno = ENOSYS;
        return -1;
    }
    (void)sigsetsize;
    if (timeout_ts) {
        if (timeout_ts->tv_sec < 0 || timeout_ts->tv_nsec < 0 ||
            timeout_ts->tv_nsec >= 1000000000L) {
            errno = EINVAL;
            return -1;
        }
        if (timeout_ts->tv_sec >= (INT_MAX / 1000)) {
            timeout_ms = INT_MAX;
        } else {
            timeout_ns = (uint64_t)timeout_ts->tv_sec * 1000000000ULL +
                         (uint64_t)timeout_ts->tv_nsec;
            timeout_ns = (timeout_ns + 999999ULL) / 1000000ULL;
            timeout_ms = timeout_ns > INT_MAX ? INT_MAX : (int)timeout_ns;
        }
    }
    return qemu_freebsd_epoll_wait(epfd, events, maxevents, timeout_ms);
}
#else
''' + epoll + r'''
#endif'''
    if source.count(epoll) != 1:
        raise SystemExit("expected one QEMU epoll safe wrapper block")
    source = source.replace(epoll, epoll_adapter, 1)

    futex = r'''#if defined(__NR_futex)
safe_syscall6(int,futex,int *,uaddr,int,op,int,val, \
              const struct timespec *,timeout,int *,uaddr2,int,val3)
#endif
#if defined(__NR_futex_time64)
safe_syscall6(int,futex_time64,int *,uaddr,int,op,int,val, \
              const struct timespec *,timeout,int *,uaddr2,int,val3)
#endif'''
    futex_adapter = r'''#if defined(__NR_futex)
#ifdef CONFIG_FREEBSD
static int safe_futex(int *uaddr, int op, int val,
                      const struct timespec *timeout, int *uaddr2, int val3)
{
    int command = op & FUTEX_CMD_MASK;
    bool private = (op & FUTEX_PRIVATE_FLAG) != 0;
    int umtx_op;
    void *timeout_size = NULL;
    const void *timeout_arg = NULL;
    struct _umtx_time absolute_timeout;

    (void)uaddr2;
    switch (command) {
    case FUTEX_WAIT:
    case FUTEX_WAIT_BITSET:
        if (command == FUTEX_WAIT_BITSET && val3 == 0) {
            errno = EINVAL;
            return -1;
        }
        umtx_op = private ? UMTX_OP_WAIT_UINT_PRIVATE : UMTX_OP_WAIT_UINT;
        if (timeout) {
            if (command == FUTEX_WAIT_BITSET) {
                absolute_timeout._timeout = *timeout;
                absolute_timeout._flags = UMTX_ABSTIME;
                absolute_timeout._clockid =
                    (op & FUTEX_CLOCK_REALTIME) ? CLOCK_REALTIME : CLOCK_MONOTONIC;
                timeout_size = (void *)(uintptr_t)sizeof(absolute_timeout);
                timeout_arg = &absolute_timeout;
            } else {
                timeout_size = (void *)(uintptr_t)sizeof(*timeout);
                timeout_arg = timeout;
            }
        }
        return safe_syscall(SYS__umtx_op, uaddr, umtx_op, (u_long)(uint32_t)val,
                            timeout_size, timeout_arg);
    case FUTEX_WAKE:
    case FUTEX_WAKE_BITSET:
        if (val < 0 || (command == FUTEX_WAKE_BITSET &&
                        (uint32_t)val3 != UINT32_MAX)) {
            errno = ENOSYS;
            return -1;
        }
        umtx_op = private ? UMTX_OP_WAKE_PRIVATE : UMTX_OP_WAKE;
        return safe_syscall(SYS__umtx_op, uaddr, umtx_op, (u_long)val,
                            NULL, NULL);
    default:
        errno = ENOSYS;
        return -1;
    }
}
#else
safe_syscall6(int,futex,int *,uaddr,int,op,int,val, \
              const struct timespec *,timeout,int *,uaddr2,int,val3)
#endif
#endif
#if defined(__NR_futex_time64)
#ifndef CONFIG_FREEBSD
safe_syscall6(int,futex_time64,int *,uaddr,int,op,int,val, \
              const struct timespec *,timeout,int *,uaddr2,int,val3)
#endif
#endif'''
    if source.count(futex) != 1:
        raise SystemExit("expected one QEMU futex safe wrapper block")
    source = source.replace(futex, futex_adapter, 1)

    preadv = r'''safe_syscall5(ssize_t, preadv, int, fd, const struct iovec *, iov, int, iovcnt,
              unsigned long, pos_l, unsigned long, pos_h)
safe_syscall5(ssize_t, pwritev, int, fd, const struct iovec *, iov, int, iovcnt,
              unsigned long, pos_l, unsigned long, pos_h)
safe_syscall6(ssize_t, preadv2, int, fd, const struct iovec *, iov, int, iovcnt,
              unsigned long, pos_l, unsigned long, pos_h, __kernel_rwf_t, flags)
safe_syscall6(ssize_t, pwritev2, int, fd, const struct iovec *, iov,
              int, iovcnt, unsigned long, pos_l, unsigned long, pos_h,
              __kernel_rwf_t, flags)'''
    preadv_adapter = r'''#ifdef CONFIG_FREEBSD
static ssize_t safe_preadv(int fd, const struct iovec *iov, int iovcnt,
                           unsigned long pos_l, unsigned long pos_h)
{
    uint64_t offset = ((uint64_t)(uint32_t)pos_h << 32) | (uint32_t)pos_l;
    return safe_syscall(SYS_preadv, fd, iov, iovcnt, offset);
}

static ssize_t safe_pwritev(int fd, const struct iovec *iov, int iovcnt,
                            unsigned long pos_l, unsigned long pos_h)
{
    uint64_t offset = ((uint64_t)(uint32_t)pos_h << 32) | (uint32_t)pos_l;
    return safe_syscall(SYS_pwritev, fd, iov, iovcnt, offset);
}

static ssize_t safe_preadv2(int fd, const struct iovec *iov, int iovcnt,
                            unsigned long pos_l, unsigned long pos_h,
                            __kernel_rwf_t flags)
{
    if (flags) { errno = ENOSYS; return -1; }
    return safe_preadv(fd, iov, iovcnt, pos_l, pos_h);
}

static ssize_t safe_pwritev2(int fd, const struct iovec *iov, int iovcnt,
                             unsigned long pos_l, unsigned long pos_h,
                             __kernel_rwf_t flags)
{
    if (flags) { errno = ENOSYS; return -1; }
    return safe_pwritev(fd, iov, iovcnt, pos_l, pos_h);
}
#else
''' + preadv + r'''
#endif'''
    if source.count(preadv) != 1:
        raise SystemExit("expected one QEMU preadv safe wrapper block")
    source = source.replace(preadv, preadv_adapter, 1)

    source = source.replace(
        "#define safe_ioctl(...) safe_syscall(__NR_ioctl, __VA_ARGS__)",
        "#define safe_ioctl(...) safe_syscall(QEMU_SAFE_SYSCALL_NR(ioctl), __VA_ARGS__)",
    )
    fcntl = r'''#ifdef __NR_fcntl64
#define safe_fcntl(...) safe_syscall(__NR_fcntl64, __VA_ARGS__)
#else
#define safe_fcntl(...) safe_syscall(__NR_fcntl, __VA_ARGS__)
#endif'''
    fcntl_adapter = r'''#ifdef CONFIG_FREEBSD
#define safe_fcntl(...) safe_syscall(QEMU_SAFE_SYSCALL_NR(fcntl), __VA_ARGS__)
#elif defined(__NR_fcntl64)
#define safe_fcntl(...) safe_syscall(__NR_fcntl64, __VA_ARGS__)
#else
#define safe_fcntl(...) safe_syscall(__NR_fcntl, __VA_ARGS__)
#endif'''
    if source.count(fcntl) != 1:
        raise SystemExit("expected one QEMU safe fcntl wrapper block")
    source = source.replace(fcntl, fcntl_adapter, 1)
    if "safe_syscall(__NR_ioctl" in source:
        raise SystemExit("FreeBSD safe ioctl mapping was incomplete")

    path.write_text(source, encoding="utf-8", newline="\n")


replace_all(
    source_dir,
    "linux-user/syscall.c",
    "stfs.f_fsid.__val[0]",
    "QEMU_HOST_STATFS_FSID0(stfs)",
    2,
)
replace_all(
    source_dir,
    "linux-user/syscall.c",
    "stfs.f_fsid.__val[1]",
    "QEMU_HOST_STATFS_FSID1(stfs)",
    2,
)
replace_all(
    source_dir,
    "linux-user/syscall.c",
    "stfs.f_namelen",
    "QEMU_HOST_STATFS_NAMELEN(stfs)",
    2,
)
replace_all(
    source_dir,
    "linux-user/syscall.c",
    "stfs.f_frsize",
    "QEMU_HOST_STATFS_FRSIZE(stfs)",
    2,
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#ifndef CLONE_IO\n#define CLONE_IO                0x80000000      /* Clone io context */\n#endif",
    """#ifdef CONFIG_FREEBSD
/* Linux clone flags are guest ABI values and are absent from FreeBSD headers. */
#ifndef CLONE_VM
#define CLONE_VM                0x00000100
#define CLONE_FS                0x00000200
#define CLONE_FILES             0x00000400
#define CLONE_SIGHAND           0x00000800
#define CLONE_VFORK             0x00004000
#define CLONE_PARENT            0x00008000
#define CLONE_THREAD            0x00010000
#define CLONE_SYSVSEM           0x00040000
#define CLONE_SETTLS            0x00080000
#define CLONE_PARENT_SETTID     0x00100000
#define CLONE_CHILD_CLEARTID    0x00200000
#define CLONE_DETACHED          0x00400000
#define CLONE_CHILD_SETTID      0x01000000
#endif
#ifndef CSIGNAL
#define CSIGNAL                 0x000000ff
#endif
#ifndef PROT_GROWSDOWN
#define PROT_GROWSDOWN          0x01000000
#endif
#endif
#ifndef CLONE_IO
#define CLONE_IO                0x80000000      /* Clone io context */
#endif""",
)
replace_all(
    source_dir,
    "linux-user/syscall.c",
    "#if defined(TARGET_NR_mq_open) && defined(__NR_mq_open)",
    "#if defined(TARGET_NR_mq_open) && defined(__NR_mq_open) && !defined(CONFIG_FREEBSD)",
    2,
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "    case TARGET_F_GETSIG:\n        ret = F_GETSIG;\n        break;",
    "    case TARGET_F_GETSIG:\n#ifdef CONFIG_FREEBSD\n        return -TARGET_EINVAL;\n#else\n        ret = F_GETSIG;\n        break;\n#endif",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "    case TARGET_F_SETSIG:\n        ret = F_SETSIG;\n        break;",
    "    case TARGET_F_SETSIG:\n#ifdef CONFIG_FREEBSD\n        return -TARGET_EINVAL;\n#else\n        ret = F_SETSIG;\n        break;\n#endif",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "    case TARGET_F_SETLEASE:\n        ret = F_SETLEASE;\n        break;",
    "    case TARGET_F_SETLEASE:\n#ifdef CONFIG_FREEBSD\n        return -TARGET_EINVAL;\n#else\n        ret = F_SETLEASE;\n        break;\n#endif",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "    case TARGET_F_GETLEASE:\n        ret = F_GETLEASE;\n        break;",
    "    case TARGET_F_GETLEASE:\n#ifdef CONFIG_FREEBSD\n        return -TARGET_EINVAL;\n#else\n        ret = F_GETLEASE;\n        break;\n#endif",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "    case TARGET_F_NOTIFY:\n        ret = F_NOTIFY;\n        break;",
    "    case TARGET_F_NOTIFY:\n#ifdef CONFIG_FREEBSD\n        return -TARGET_EINVAL;\n#else\n        ret = F_NOTIFY;\n        break;\n#endif",
)
wrap_between(
    source_dir,
    "linux-user/syscall.c",
    "    case TARGET_NR_mount:\n",
    "#if defined(TARGET_NR_umount) || defined(TARGET_NR_oldumount)",
    "#ifdef CONFIG_FREEBSD\n    case TARGET_NR_mount:\n        return -TARGET_ENOSYS;\n#else\n",
    "#endif /* CONFIG_FREEBSD */\n",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#ifdef TARGET_NR_mlock2\n    case TARGET_NR_mlock2:\n        if (arg3 & ~TARGET_MLOCK_ONFAULT) {\n            return -TARGET_EINVAL;\n        }\n        return get_errno(mlock2(g2h(cpu, arg1), arg2,\n                                 (arg3 & TARGET_MLOCK_ONFAULT) ?\n                                 MLOCK_ONFAULT : 0));\n#endif",
    "#ifdef TARGET_NR_mlock2\n    case TARGET_NR_mlock2:\n#ifdef CONFIG_FREEBSD\n        if (arg3) {\n            return -TARGET_ENOSYS;\n        }\n        return get_errno(mlock(g2h(cpu, arg1), arg2));\n#else\n        if (arg3 & ~TARGET_MLOCK_ONFAULT) {\n            return -TARGET_EINVAL;\n        }\n        return get_errno(mlock2(g2h(cpu, arg1), arg2,\n                                 (arg3 & TARGET_MLOCK_ONFAULT) ?\n                                 MLOCK_ONFAULT : 0));\n#endif\n#endif",
)
replace_once(
    source_dir,
    "linux-user/ioctls.h",
    "#ifdef HAVE_SYS_KCOV_H\n  IOCTL(KCOV_ENABLE, 0, TYPE_NULL)",
    "#if defined(HAVE_SYS_KCOV_H) && !defined(CONFIG_FREEBSD)\n  IOCTL(KCOV_ENABLE, 0, TYPE_NULL)",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "prctl(PR_GET_PDEATHSIG, &deathsig,",
    "prctl(PR_GET_PDEATHSIG, (unsigned long)(uintptr_t)&deathsig,",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "prctl(PR_GET_CHILD_SUBREAPER, &val,",
    "prctl(PR_GET_CHILD_SUBREAPER, (unsigned long)(uintptr_t)&val,",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/prctl.h>",
    """#ifdef CONFIG_FREEBSD
/* Linux prctl request numbers used by the guest syscall translator. */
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
#define PR_SET_NAME 15
#define PR_GET_NAME 16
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
#define PR_SET_FP_MODE 45
#define PR_GET_FP_MODE 46
#define PR_CAP_AMBIENT 47
#define PR_SVE_SET_VL 50
#define PR_SVE_GET_VL 51
#define PR_SVE_VL_LEN_MASK 0xffff
#define PR_SVE_VL_INHERIT (1 << 17)
#define PR_GET_SPECULATION_CTRL 52
#define PR_SET_SPECULATION_CTRL 53
#define PR_PAC_RESET_KEYS 54
#define PR_SET_TAGGED_ADDR_CTRL 55
#define PR_GET_TAGGED_ADDR_CTRL 56
#define PR_SET_IO_FLUSHER 57
#define PR_GET_IO_FLUSHER 58
#define PR_SET_SYSCALL_USER_DISPATCH 59
#define PR_SYS_DISPATCH_OFF 0
#define PR_SYS_DISPATCH_ON 1
#define SYSCALL_DISPATCH_FILTER_ALLOW 0
#define SYSCALL_DISPATCH_FILTER_BLOCK 1
#define PR_SME_SET_VL 63
#define PR_SME_GET_VL 64
#define PR_SME_VL_LEN_MASK 0xffff
#define PR_SME_VL_INHERIT (1 << 17)
#define PR_GET_SHADOW_STACK_STATUS 74
#define PR_SET_SHADOW_STACK_STATUS 75
#define PR_LOCK_SHADOW_STACK_STATUS 76
#define PR_FP_MODE_FR (1 << 0)
#define PR_FP_MODE_FRE (1 << 1)
#define PR_PAC_APIAKEY (1UL << 0)
#define PR_PAC_APIBKEY (1UL << 1)
#define PR_PAC_APDAKEY (1UL << 2)
#define PR_PAC_APDBKEY (1UL << 3)
#define PR_PAC_APGAKEY (1UL << 4)
#define PR_TAGGED_ADDR_ENABLE (1UL << 0)
static __thread int qemu_freebsd_no_new_privs;
static int qemu_freebsd_prctl(int option, unsigned long arg2,
                              unsigned long arg3, unsigned long arg4,
                              unsigned long arg5)
{
    (void)arg3;
    (void)arg4;
    (void)arg5;
    switch (option) {
    case PR_GET_NAME:
        if (arg2) memset((void *)arg2, 0, 16);
        return 0;
    case PR_SET_NAME:
    case PR_SET_PDEATHSIG:
    case PR_SET_DUMPABLE:
        return 0;
    case PR_GET_PDEATHSIG:
    case PR_GET_CHILD_SUBREAPER:
        if (arg2) *(int *)arg2 = 0;
        return 0;
    case PR_SET_CHILD_SUBREAPER:
        return arg2 <= 1 ? 0 : (errno = EINVAL, -1);
    case PR_GET_DUMPABLE:
        return 1;
    case PR_GET_NO_NEW_PRIVS:
        return qemu_freebsd_no_new_privs;
    case PR_SET_NO_NEW_PRIVS:
        if (arg2 != 1) { errno = EINVAL; return -1; }
        qemu_freebsd_no_new_privs = 1;
        return 0;
    default:
        errno = ENOSYS;
        return -1;
    }
}
#define prctl qemu_freebsd_prctl
#else
#include <sys/prctl.h>
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/swap.h>",
    """#ifdef CONFIG_FREEBSD
static int qemu_freebsd_swapon(const char *path, int flags)
{ (void)path; (void)flags; errno = ENOSYS; return -1; }
static int qemu_freebsd_swapoff(const char *path)
{ (void)path; errno = ENOSYS; return -1; }
#define swapon qemu_freebsd_swapon
#define swapoff qemu_freebsd_swapoff
#else
#include <sys/swap.h>
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/sysinfo.h>",
    """#ifdef CONFIG_FREEBSD
#include <sys/sysctl.h>
struct sysinfo {
    long uptime;
    unsigned long loads[3];
    unsigned long totalram, freeram, sharedram, bufferram;
    unsigned long totalswap, freeswap;
    unsigned short procs, pad;
    unsigned long totalhigh, freehigh;
    unsigned int mem_unit;
};
static int sysinfo(struct sysinfo *value)
{
    unsigned long long physmem = 0;
    unsigned int free_pages = 0;
    struct timespec uptime = {0, 0};
    size_t size = sizeof(physmem);
    memset(value, 0, sizeof(*value));
    (void)sysctlbyname("hw.physmem", &physmem, &size, NULL, 0);
    size = sizeof(free_pages);
    (void)sysctlbyname("vm.stats.vm.v_free_count", &free_pages, &size, NULL, 0);
    (void)clock_gettime(CLOCK_MONOTONIC, &uptime);
    value->uptime = uptime.tv_sec;
    value->totalram = (unsigned long)physmem;
    value->freeram = (unsigned long)free_pages * (unsigned long)getpagesize();
    value->mem_unit = 1;
    value->procs = 1;
    return 0;
}
#else
#include <sys/sysinfo.h>
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/statfs.h>",
    """#ifdef CONFIG_FREEBSD
#include <sys/mount.h>
#else
#include <sys/statfs.h>
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/resource.h>",
    """#include <sys/resource.h>
#ifdef CONFIG_FREEBSD
/* Linux compatibility names required by QEMU's guest syscall tables. */
typedef off_t loff_t;
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE (MAP_FIXED | MAP_EXCL)
#endif
#ifndef RLIMIT_LOCKS
#define RLIMIT_LOCKS (-1)
#endif
#ifndef RLIMIT_MSGQUEUE
#define RLIMIT_MSGQUEUE (-1)
#endif
#ifndef RLIMIT_NICE
#define RLIMIT_NICE (-1)
#endif
#ifndef RLIMIT_RTPRIO
#define RLIMIT_RTPRIO (-1)
#endif
#ifndef RLIMIT_SIGPENDING
#define RLIMIT_SIGPENDING (-1)
#endif
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <netinet/in.h>",
    """#include <netinet/in.h>
#ifdef CONFIG_FREEBSD
/* Linux socket levels and options used by QEMU's guest ABI conversion. */
#ifndef SOL_IP
#define SOL_IP 0
#endif
#ifndef SOL_TCP
#define SOL_TCP 6
#endif
#ifndef SOL_IPV6
#define SOL_IPV6 41
#endif
#ifndef SOL_UDP
#define SOL_UDP 17
#endif
#ifndef SOL_ICMPV6
#define SOL_ICMPV6 58
#endif
#ifndef SOL_RAW
#define SOL_RAW 255
#endif
#ifndef SOL_ALG
#define SOL_ALG 279
#endif
#ifndef IP_ROUTER_ALERT
#define IP_ROUTER_ALERT 5
#endif
#ifndef IP_PKTINFO
#define IP_PKTINFO 8
#endif
#ifndef IP_MTU_DISCOVER
#define IP_MTU_DISCOVER 10
#endif
#ifndef IP_RECVERR
#define IP_RECVERR 11
#endif
#ifndef IPV6_ADD_MEMBERSHIP
#define IPV6_ADD_MEMBERSHIP 20
#endif
#ifndef IPV6_DROP_MEMBERSHIP
#define IPV6_DROP_MEMBERSHIP 21
#endif
#ifndef _STRUCT_IN_PKTINFO
struct in_pktinfo {
    int ipi_ifindex;
    struct in_addr ipi_spec_dst;
    struct in_addr ipi_addr;
};
#endif
/* Avoid interpreting Linux-only option numbers as unrelated FreeBSD options. */
#ifndef SO_ATTACH_FILTER
#define SO_ATTACH_FILTER (-1)
#endif
#ifndef SO_BINDTODEVICE
#define SO_BINDTODEVICE (-1)
#endif
#ifndef SO_SNDBUFFORCE
#define SO_SNDBUFFORCE SO_SNDBUF
#endif
#ifndef SO_RCVBUFFORCE
#define SO_RCVBUFFORCE SO_RCVBUF
#endif
#ifndef SO_NO_CHECK
#define SO_NO_CHECK (-1)
#endif
#ifndef SO_PRIORITY
#define SO_PRIORITY (-1)
#endif
#ifndef SO_PASSCRED
#define SO_PASSCRED (-1)
#endif
#ifndef SO_PASSSEC
#define SO_PASSSEC (-1)
#endif
#ifndef SO_PEERCRED
#define SO_PEERCRED (-1)
#endif
#ifndef SO_PEERSEC
#define SO_PEERSEC (-1)
#endif
#ifndef SOCK_PACKET
#define SOCK_PACKET 10
#endif
#ifndef UIO_MAXIOV
#define UIO_MAXIOV 1024
#endif
#endif""",
)
replace_all(
    source_dir,
    "linux-user/syscall.c",
    "    case SOL_IP:\n        switch(optname) {",
    "    case SOL_IP:\n#ifdef CONFIG_FREEBSD\n        ret = -TARGET_ENOPROTOOPT;\n        break;\n#else\n        switch(optname) {",
    2,
)
replace_all(
    source_dir,
    "linux-user/syscall.c",
    "\n        break;\n    case SOL_IPV6:",
    "\n        break;\n#endif\n    case SOL_IPV6:",
    2,
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "            ret = get_errno(getsockopt(sockfd, level, optname, &val, &lv));\n            goto write_ret;\n            break;",
    """            ret = get_errno(getsockopt(sockfd, level, optname, &val, &lv));
            if (ret < 0)
                return ret;
            if (!optval_addr) {
                len = 0;
            } else if (len < sizeof(int) && len > 0 && val >= 0 && val < 255) {
                len = 1;
                if (put_user_u8(val, optval_addr)) {
                    return -TARGET_EFAULT;
                }
            } else {
                if (len > sizeof(int))
                    len = sizeof(int);
                if (put_user_u32(val, optval_addr)) {
                    return -TARGET_EFAULT;
                }
            }
            if (put_user_u32(len, optlen)) {
                return -TARGET_EFAULT;
            }
            break;""",
)
wrap_between(
    source_dir,
    "linux-user/syscall.c",
    "#ifndef TARGET_SEMID64_DS\n/* asm-generic version of this struct */",
    "/* kernel structure types definitions */",
    "#ifndef CONFIG_FREEBSD\n",
    "#endif /* !CONFIG_FREEBSD: SysV IPC host layouts are not Linux compatible */\n\n",
)
stub_freebsd_sysv_dispatch(source_dir)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <linux/netlink.h>",
    """#include <linux/netlink.h>
#ifdef CONFIG_FREEBSD
/* Linux guest netlink family values; PS5 has no native netlink sockets. */
#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif
#ifndef PF_NETLINK
#define PF_NETLINK AF_NETLINK
#endif
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "case TARGET_SO_DOMAIN:\n            optname = SO_DOMAIN;\n            goto int_case;",
    """case TARGET_SO_DOMAIN:
#ifdef CONFIG_FREEBSD
            /* PS5's socket API does not expose SO_DOMAIN. */
            return -TARGET_ENOPROTOOPT;
#else
            optname = SO_DOMAIN;
            goto int_case;
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "{ TARGET_O_SYNC,      TARGET_O_DSYNC,     O_SYNC,      O_DSYNC,     },",
    "/* PS5 has no O_DSYNC; its O_SYNC is the safe stronger equivalent. */\n"
    "  { TARGET_O_SYNC,      TARGET_O_DSYNC,     O_SYNC,      O_SYNC,      },",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#define winsize host_winsize",
    """#ifdef CONFIG_FREEBSD
/* Use FreeBSD's public tty header before Linux UAPI renames winsize. */
#include <sys/ttycom.h>
#endif
#define winsize host_winsize""",
)
replace_once(
    source_dir,
    "include/qemu/memfd.h",
    "#if defined CONFIG_LINUX && !defined CONFIG_MEMFD\nint memfd_create(const char *name, unsigned int flags);\n#endif",
    "#if (defined CONFIG_LINUX && !defined CONFIG_MEMFD) || defined CONFIG_FREEBSD\n"
    "int memfd_create(const char *name, unsigned int flags);\n"
    "#endif",
)
replace_once(
    source_dir,
    "util/memfd.c",
    """#if defined CONFIG_LINUX && !defined CONFIG_MEMFD
#include <sys/syscall.h>
#include <asm/unistd.h>

int memfd_create(const char *name, unsigned int flags)
{
#ifdef __NR_memfd_create
    return syscall(__NR_memfd_create, name, flags);
#else
    errno = ENOSYS;
    return -1;
#endif
}
#endif""",
    """#if defined CONFIG_LINUX && !defined CONFIG_MEMFD
#include <sys/syscall.h>
#include <asm/unistd.h>

int memfd_create(const char *name, unsigned int flags)
{
#ifdef __NR_memfd_create
    return syscall(__NR_memfd_create, name, flags);
#else
    errno = ENOSYS;
    return -1;
#endif
}
#elif defined CONFIG_FREEBSD
/* PS5 has no memfd_create. Use an unlinked temporary file as its backing. */
#ifndef MFD_NOEXEC_SEAL
#define MFD_NOEXEC_SEAL 0x0008U
#endif
int memfd_create(const char *name, unsigned int flags)
{
    gchar *filename;
    int fd, fdflags, saved_errno;
    const unsigned int supported = MFD_CLOEXEC | MFD_ALLOW_SEALING |
                                   MFD_NOEXEC_SEAL;

    (void)name;
    if (flags & MFD_HUGETLB) {
        errno = ENOSYS;
        return -1;
    }
    if (flags & ~supported) {
        errno = EINVAL;
        return -1;
    }

    filename = g_strdup_printf("%s/qemu-memfd-XXXXXX", g_get_tmp_dir());
    fd = mkstemp(filename);
    if (fd < 0) {
        saved_errno = errno;
        g_free(filename);
        errno = saved_errno;
        return -1;
    }
    if (unlink(filename) != 0) {
        saved_errno = errno;
        close(fd);
        g_free(filename);
        errno = saved_errno;
        return -1;
    }
    g_free(filename);

    if (flags & MFD_CLOEXEC) {
        fdflags = fcntl(fd, F_GETFD);
        if (fdflags < 0 || fcntl(fd, F_SETFD, fdflags | FD_CLOEXEC) < 0) {
            saved_errno = errno;
            close(fd);
            errno = saved_errno;
            return -1;
        }
    }
    return fd;
}
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "_syscall4(int, reboot, int, magic1, int, magic2, unsigned int, cmd,",
    """#ifdef CONFIG_FREEBSD
#define reboot qemu_guest_reboot
#endif
_syscall4(int, reboot, int, magic1, int, magic2, unsigned int, cmd,""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "_syscall5(int, kcmp, pid_t, pid1, pid_t, pid2, int, type,",
    """#ifdef CONFIG_FREEBSD
#define kcmp qemu_guest_kcmp
#endif
_syscall5(int, kcmp, pid_t, pid1, pid_t, pid2, int, type,""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <linux/icmp.h>",
    """#ifdef CONFIG_FREEBSD
/* Linux UAPI libc-compat.h assumes a non-glibc libc defines none of the
 * conflicting IPv6 structures. FreeBSD already supplied them via netinet/in.h. */
#undef __UAPI_DEF_IN6_ADDR
#define __UAPI_DEF_IN6_ADDR 0
#undef __UAPI_DEF_IN6_ADDR_ALT
#define __UAPI_DEF_IN6_ADDR_ALT 0
#undef __UAPI_DEF_SOCKADDR_IN6
#define __UAPI_DEF_SOCKADDR_IN6 0
#undef __UAPI_DEF_IPV6_MREQ
#define __UAPI_DEF_IPV6_MREQ 0
#undef __UAPI_DEF_IPPROTO_V6
#define __UAPI_DEF_IPPROTO_V6 0
#undef __UAPI_DEF_IPV6_OPTIONS
#define __UAPI_DEF_IPV6_OPTIONS 0
#undef __UAPI_DEF_IN6_PKTINFO
#define __UAPI_DEF_IN6_PKTINFO 0
#undef __UAPI_DEF_IP6_MTUINFO
#define __UAPI_DEF_IP6_MTUINFO 0
#endif
#include <linux/icmp.h>""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <netpacket/packet.h>",
    """#ifndef CONFIG_FREEBSD
#include <netpacket/packet.h>
#else
/* These Linux-only address types are carried through QEMU's guest ABI. */
#define AF_PACKET 17
struct sockaddr_ll {
    unsigned short sll_family;
    unsigned short sll_protocol;
    int sll_ifindex;
    unsigned short sll_hatype;
    unsigned char sll_pkttype;
    unsigned char sll_halen;
    unsigned char sll_addr[8];
};
#ifndef SCM_CREDENTIALS
#define SCM_CREDENTIALS 2
#endif
struct ucred {
    pid_t pid;
    uid_t uid;
    gid_t gid;
};
#endif""",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#include <sys/timex.h>",
    "#ifndef CONFIG_FREEBSD\n#include <sys/timex.h>\n#endif",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#if defined(TARGET_NR_adjtimex) || \\\n    (defined(TARGET_NR_clock_adjtime) && defined(CONFIG_CLOCK_ADJTIME))",
    "#if !defined(CONFIG_FREEBSD) && (defined(TARGET_NR_adjtimex) || \\\n    (defined(TARGET_NR_clock_adjtime) && defined(CONFIG_CLOCK_ADJTIME)))",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#if defined(TARGET_NR_clock_adjtime64) && defined(CONFIG_CLOCK_ADJTIME)\nstatic inline abi_long target_to_host_timex64",
    "#if !defined(CONFIG_FREEBSD) && defined(TARGET_NR_clock_adjtime64) && defined(CONFIG_CLOCK_ADJTIME)\nstatic inline abi_long target_to_host_timex64",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#if defined(TARGET_NR_clock_adjtime64) && defined(CONFIG_CLOCK_ADJTIME)\n    case TARGET_NR_clock_adjtime64:",
    "#if !defined(CONFIG_FREEBSD) && defined(TARGET_NR_clock_adjtime64) && defined(CONFIG_CLOCK_ADJTIME)\n    case TARGET_NR_clock_adjtime64:",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#if defined(TARGET_NR_clock_adjtime) && defined(CONFIG_CLOCK_ADJTIME)\n    case TARGET_NR_clock_adjtime:",
    "#if !defined(CONFIG_FREEBSD) && defined(TARGET_NR_clock_adjtime) && defined(CONFIG_CLOCK_ADJTIME)\n    case TARGET_NR_clock_adjtime:",
)
replace_once(
    source_dir,
    "linux-user/syscall.c",
    "#if defined(TARGET_NR_adjtimex)\n    case TARGET_NR_adjtimex:",
    "#if defined(TARGET_NR_adjtimex) && !defined(CONFIG_FREEBSD)\n    case TARGET_NR_adjtimex:",
)
replace_once(
    source_dir,
    "linux-user/strace.c",
    "#include <netinet/udp.h>",
    """#include <netinet/udp.h>
#ifdef CONFIG_FREEBSD
/* Linux guest ABI values used by this syscall trace formatter. */
#undef MSG_OOB
#define MSG_OOB 0x0001
#undef MSG_PEEK
#define MSG_PEEK 0x0002
#undef MSG_DONTROUTE
#define MSG_DONTROUTE 0x0004
#undef MSG_CTRUNC
#define MSG_CTRUNC 0x0008
#undef MSG_TRUNC
#define MSG_TRUNC 0x0020
#undef MSG_DONTWAIT
#define MSG_DONTWAIT 0x0040
#undef MSG_EOR
#define MSG_EOR 0x0080
#undef MSG_WAITALL
#define MSG_WAITALL 0x0100
#undef MSG_CONFIRM
#define MSG_CONFIRM 0x0800
#undef MSG_ERRQUEUE
#define MSG_ERRQUEUE 0x2000
#undef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0x4000
#undef MSG_MORE
#define MSG_MORE 0x8000
#undef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0x40000000
#undef MSG_STAT
#define MSG_STAT 11
#undef MSG_INFO
#define MSG_INFO 12
#undef MS_RDONLY
#define MS_RDONLY 1
#undef MS_NOSUID
#define MS_NOSUID 2
#undef MS_NODEV
#define MS_NODEV 4
#undef MS_NOEXEC
#define MS_NOEXEC 8
#undef MS_SYNCHRONOUS
#define MS_SYNCHRONOUS 16
#undef MS_REMOUNT
#define MS_REMOUNT 32
#undef MS_MANDLOCK
#define MS_MANDLOCK 64
#undef MS_DIRSYNC
#define MS_DIRSYNC 128
#undef MS_NOATIME
#define MS_NOATIME 1024
#undef MS_NODIRATIME
#define MS_NODIRATIME 2048
#undef MS_BIND
#define MS_BIND 4096
#undef MS_MOVE
#define MS_MOVE 8192
#undef MS_RELATIME
#define MS_RELATIME (1U << 21)
#undef SHM_RDONLY
#define SHM_RDONLY 010000
#undef SHM_RND
#define SHM_RND 020000
#undef SHM_REMAP
#define SHM_REMAP 040000
#undef SHM_EXEC
#define SHM_EXEC 0100000
#undef SHM_LOCK
#define SHM_LOCK 11
#undef SHM_UNLOCK
#define SHM_UNLOCK 12
#undef SHM_STAT
#define SHM_STAT 13
#undef SHM_INFO
#define SHM_INFO 14
/* Linux guest mmap and clone flags used only when formatting traces. */
#undef PROT_NONE
#define PROT_NONE 0x0
#undef PROT_READ
#define PROT_READ 0x1
#undef PROT_WRITE
#define PROT_WRITE 0x2
#undef PROT_EXEC
#define PROT_EXEC 0x4
#undef PROT_SEM
#define PROT_SEM 0x8
#undef PROT_GROWSDOWN
#define PROT_GROWSDOWN 0x01000000
#undef PROT_GROWSUP
#define PROT_GROWSUP 0x02000000
#undef CLONE_NEWTIME
#define CLONE_NEWTIME 0x00000080
#undef CLONE_VM
#define CLONE_VM 0x00000100
#undef CLONE_FS
#define CLONE_FS 0x00000200
#undef CLONE_FILES
#define CLONE_FILES 0x00000400
#undef CLONE_SIGHAND
#define CLONE_SIGHAND 0x00000800
#undef CLONE_PIDFD
#define CLONE_PIDFD 0x00001000
#undef CLONE_PTRACE
#define CLONE_PTRACE 0x00002000
#undef CLONE_VFORK
#define CLONE_VFORK 0x00004000
#undef CLONE_PARENT
#define CLONE_PARENT 0x00008000
#undef CLONE_THREAD
#define CLONE_THREAD 0x00010000
#undef CLONE_NEWNS
#define CLONE_NEWNS 0x00020000
#undef CLONE_SYSVSEM
#define CLONE_SYSVSEM 0x00040000
#undef CLONE_SETTLS
#define CLONE_SETTLS 0x00080000
#undef CLONE_PARENT_SETTID
#define CLONE_PARENT_SETTID 0x00100000
#undef CLONE_CHILD_CLEARTID
#define CLONE_CHILD_CLEARTID 0x00200000
#undef CLONE_DETACHED
#define CLONE_DETACHED 0x00400000
#undef CLONE_UNTRACED
#define CLONE_UNTRACED 0x00800000
#undef CLONE_CHILD_SETTID
#define CLONE_CHILD_SETTID 0x01000000
#undef CLONE_NEWCGROUP
#define CLONE_NEWCGROUP 0x02000000
#undef CLONE_NEWUTS
#define CLONE_NEWUTS 0x04000000
#undef CLONE_NEWIPC
#define CLONE_NEWIPC 0x08000000
#undef CLONE_NEWUSER
#define CLONE_NEWUSER 0x10000000
#undef CLONE_NEWPID
#define CLONE_NEWPID 0x20000000
#undef CLONE_NEWNET
#define CLONE_NEWNET 0x40000000
#undef CLONE_IO
#define CLONE_IO 0x80000000
#undef CLONE_CLEAR_SIGHAND
#define CLONE_CLEAR_SIGHAND (1ULL << 32)
/* Linux guest mmap flags; several are absent or differently valued on BSD. */
#undef MAP_SHARED
#define MAP_SHARED 0x01
#undef MAP_PRIVATE
#define MAP_PRIVATE 0x02
#undef MAP_SHARED_VALIDATE
#define MAP_SHARED_VALIDATE 0x03
#undef MAP_TYPE
#define MAP_TYPE 0x0f
#undef MAP_FIXED
#define MAP_FIXED 0x10
#undef MAP_ANONYMOUS
#define MAP_ANONYMOUS 0x20
#undef MAP_GROWSDOWN
#define MAP_GROWSDOWN 0x0100
#undef MAP_DENYWRITE
#define MAP_DENYWRITE 0x0800
#undef MAP_EXECUTABLE
#define MAP_EXECUTABLE 0x1000
#undef MAP_LOCKED
#define MAP_LOCKED 0x2000
#undef MAP_NORESERVE
#define MAP_NORESERVE 0x4000
#undef MAP_POPULATE
#define MAP_POPULATE 0x008000
#undef MAP_NONBLOCK
#define MAP_NONBLOCK 0x010000
#undef MAP_STACK
#define MAP_STACK 0x020000
#undef MAP_HUGETLB
#define MAP_HUGETLB 0x040000
#undef MAP_SYNC
#define MAP_SYNC 0x080000
#undef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#undef MAP_UNINITIALIZED
#define MAP_UNINITIALIZED 0x4000000
/* Linux guest fallocate and futex command values for trace formatting. */
#undef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#undef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#undef FALLOC_FL_NO_HIDE_STALE
#define FALLOC_FL_NO_HIDE_STALE 0x04
#undef FALLOC_FL_COLLAPSE_RANGE
#define FALLOC_FL_COLLAPSE_RANGE 0x08
#undef FALLOC_FL_ZERO_RANGE
#define FALLOC_FL_ZERO_RANGE 0x10
#undef FALLOC_FL_INSERT_RANGE
#define FALLOC_FL_INSERT_RANGE 0x20
#undef FALLOC_FL_UNSHARE_RANGE
#define FALLOC_FL_UNSHARE_RANGE 0x40
#undef FUTEX_WAIT
#define FUTEX_WAIT 0
#undef FUTEX_WAKE
#define FUTEX_WAKE 1
#undef FUTEX_FD
#define FUTEX_FD 2
#undef FUTEX_REQUEUE
#define FUTEX_REQUEUE 3
#undef FUTEX_CMP_REQUEUE
#define FUTEX_CMP_REQUEUE 4
#undef FUTEX_WAKE_OP
#define FUTEX_WAKE_OP 5
#undef FUTEX_LOCK_PI
#define FUTEX_LOCK_PI 6
#undef FUTEX_UNLOCK_PI
#define FUTEX_UNLOCK_PI 7
#undef FUTEX_TRYLOCK_PI
#define FUTEX_TRYLOCK_PI 8
#undef FUTEX_WAIT_BITSET
#define FUTEX_WAIT_BITSET 9
#undef FUTEX_WAKE_BITSET
#define FUTEX_WAKE_BITSET 10
#undef FUTEX_WAIT_REQUEUE_PI
#define FUTEX_WAIT_REQUEUE_PI 11
#undef FUTEX_CMP_REQUEUE_PI
#define FUTEX_CMP_REQUEUE_PI 12
#undef FUTEX_LOCK_PI2
#define FUTEX_LOCK_PI2 13
#undef FUTEX_PRIVATE_FLAG
#define FUTEX_PRIVATE_FLAG 128
#undef FUTEX_CLOCK_REALTIME
#define FUTEX_CLOCK_REALTIME 256
#undef FUTEX_BITSET_MATCH_ANY
#define FUTEX_BITSET_MATCH_ANY 0xffffffff
#endif""",
)
replace_once(
    source_dir,
    "linux-user/strace.c",
    "#include <linux/if_packet.h>",
    """#ifdef CONFIG_FREEBSD
/* Linux packet-type values are part of the guest sockaddr_ll ABI. */
#undef AF_PACKET
#define AF_PACKET 17
#undef PF_PACKET
#define PF_PACKET 17
#define PACKET_HOST 0
#define PACKET_BROADCAST 1
#define PACKET_MULTICAST 2
#define PACKET_OTHERHOST 3
#define PACKET_OUTGOING 4
#else
#include <linux/if_packet.h>
#endif""",
)
replace_once(
    source_dir,
    "linux-user/strace.c",
    "#include <linux/in6.h>",
    """#ifdef CONFIG_FREEBSD
/* strace reports Linux guest ABI option values, not FreeBSD's host values. */
#undef IPV6_ADDRFORM
#define IPV6_ADDRFORM 1
#undef IPV6_2292PKTINFO
#define IPV6_2292PKTINFO 2
#undef IPV6_2292HOPOPTS
#define IPV6_2292HOPOPTS 3
#undef IPV6_2292DSTOPTS
#define IPV6_2292DSTOPTS 4
#undef IPV6_2292RTHDR
#define IPV6_2292RTHDR 5
#undef IPV6_CHECKSUM
#define IPV6_CHECKSUM 7
#undef IPV6_2292HOPLIMIT
#define IPV6_2292HOPLIMIT 8
#undef IPV6_UNICAST_HOPS
#define IPV6_UNICAST_HOPS 16
#undef IPV6_MULTICAST_HOPS
#define IPV6_MULTICAST_HOPS 18
#undef IPV6_MULTICAST_LOOP
#define IPV6_MULTICAST_LOOP 19
#undef IPV6_ADD_MEMBERSHIP
#define IPV6_ADD_MEMBERSHIP 20
#undef IPV6_DROP_MEMBERSHIP
#define IPV6_DROP_MEMBERSHIP 21
#undef IPV6_MTU_DISCOVER
#define IPV6_MTU_DISCOVER 23
#undef IPV6_MTU
#define IPV6_MTU 24
#undef IPV6_RECVERR
#define IPV6_RECVERR 25
#undef IPV6_V6ONLY
#define IPV6_V6ONLY 26
#undef IPV6_RECVPKTINFO
#define IPV6_RECVPKTINFO 49
#undef IPV6_PKTINFO
#define IPV6_PKTINFO 50
#undef IPV6_RECVHOPLIMIT
#define IPV6_RECVHOPLIMIT 51
#undef IPV6_RECVHOPOPTS
#define IPV6_RECVHOPOPTS 53
#undef IPV6_RECVRTHDR
#define IPV6_RECVRTHDR 56
#undef IPV6_RECVDSTOPTS
#define IPV6_RECVDSTOPTS 58
#undef IPV6_RECVPATHMTU
#define IPV6_RECVPATHMTU 60
#undef IPV6_RECVTCLASS
#define IPV6_RECVTCLASS 66
#undef IPV6_TCLASS
#define IPV6_TCLASS 67
#undef IPV6_ADDR_PREFERENCES
#define IPV6_ADDR_PREFERENCES 72
#undef IPV6_RECVORIGDSTADDR
#define IPV6_RECVORIGDSTADDR 74
#undef IPV6_TRANSPARENT
#define IPV6_TRANSPARENT 75
#undef IPV6_FREEBIND
#define IPV6_FREEBIND 78
#else
#include <linux/in6.h>
#endif""",
)
replace_once(
    source_dir,
    "linux-user/strace.c",
    "#include <linux/netlink.h>",
    """#ifdef CONFIG_FREEBSD
/* Linux guest address-family and protocol values used by strace. */
#undef AF_NETLINK
#define AF_NETLINK 16
#undef PF_NETLINK
#define PF_NETLINK 16
#undef NETLINK_ROUTE
#define NETLINK_ROUTE 0
#undef NETLINK_UNUSED
#define NETLINK_UNUSED 1
#undef NETLINK_USERSOCK
#define NETLINK_USERSOCK 2
#undef NETLINK_FIREWALL
#define NETLINK_FIREWALL 3
#undef NETLINK_SOCK_DIAG
#define NETLINK_SOCK_DIAG 4
#undef NETLINK_NFLOG
#define NETLINK_NFLOG 5
#undef NETLINK_XFRM
#define NETLINK_XFRM 6
#undef NETLINK_SELINUX
#define NETLINK_SELINUX 7
#undef NETLINK_ISCSI
#define NETLINK_ISCSI 8
#undef NETLINK_AUDIT
#define NETLINK_AUDIT 9
#undef NETLINK_FIB_LOOKUP
#define NETLINK_FIB_LOOKUP 10
#undef NETLINK_CONNECTOR
#define NETLINK_CONNECTOR 11
#undef NETLINK_NETFILTER
#define NETLINK_NETFILTER 12
#undef NETLINK_IP6_FW
#define NETLINK_IP6_FW 13
#undef NETLINK_DNRTMSG
#define NETLINK_DNRTMSG 14
#undef NETLINK_KOBJECT_UEVENT
#define NETLINK_KOBJECT_UEVENT 15
#undef NETLINK_GENERIC
#define NETLINK_GENERIC 16
#undef NETLINK_SCSITRANSPORT
#define NETLINK_SCSITRANSPORT 18
#undef NETLINK_ECRYPTFS
#define NETLINK_ECRYPTFS 19
#undef NETLINK_RDMA
#define NETLINK_RDMA 20
#undef NETLINK_CRYPTO
#define NETLINK_CRYPTO 21
#undef NETLINK_SMC
#define NETLINK_SMC 22
#else
#include <linux/netlink.h>
#endif""",
)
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
/* Linux guest shmat flag; FreeBSD has no executable-attach equivalent. */
#ifndef SHM_EXEC
#define SHM_EXEC 0100000
#endif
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
    "meson.build",
    """config_host_data.set('CONFIG_RTNETLINK',
                     cc.has_header_symbol('linux/rtnetlink.h', 'IFLA_PROTO_DOWN'))""",
    """config_host_data.set('CONFIG_RTNETLINK',
                     host_machine.system() != 'freebsd' and
                     cc.has_header_symbol('linux/rtnetlink.h', 'IFLA_PROTO_DOWN'))""",
)
replace_once(
    source_dir,
    "meson.build",
    "config_host_data.set('CONFIG_SENDFILE', cc.has_function('sendfile'))",
    "config_host_data.set('CONFIG_SENDFILE',\n"
    "                     host_machine.system() != 'freebsd' and cc.has_function('sendfile'))",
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
    "linux-user/qemu.h",
    "#define SIGSET_T_SIZE (_NSIG / 8)",
    """#ifdef CONFIG_FREEBSD
#ifndef _NSIG
#define _NSIG (SIGRTMAX + 1)
#endif
#endif
#define SIGSET_T_SIZE (_NSIG / 8)""",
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
# Keep QEMU's upstream poll-based event loop on FreeBSD; CONFIG_EPOLL is Linux-only.
replace_once(
    source_dir,
    "meson.build",
    "config_host_data.set('CONFIG_EPOLL', host_os == 'linux')",
    """epoll_shim_dep = dependency('epoll-shim', required: host_os == 'freebsd')
config_host_data.set('CONFIG_EPOLL', host_os == 'linux')""",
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
    "linux_user_ss.add(rt)\nif host_os == 'freebsd'\n  linux_user_ss.add(epoll_shim_dep)\n  if inotify.found()\n    linux_user_ss.add(inotify)\n  endif\nendif\n",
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
    "meson.build",
    "util_ss = ss.source_set()\n",
    "util_ss = ss.source_set()\nif host_os == 'freebsd'\n  util_ss.add(epoll_shim_dep)\nendif\n",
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

replace_once(
    source_dir,
    "linux-user/mmap.c",
    '#include "target_mman.h"\n',
    '#include "target_mman.h"\n#ifdef CONFIG_FREEBSD\n#ifndef TARGET_MADV_HWPOISON\n#define TARGET_MADV_HWPOISON 100\n#endif\n#endif\n',
)
replace_once(
    source_dir,
    "linux-user/mmap.c",
    """abi_ulong target_shmat(CPUArchState *cpu_env, int shmid,
                       abi_ulong shmaddr, int shmflg)
{
    CPUState *cpu = env_cpu(cpu_env);
    struct shmid_ds shm_info;
    int ret;
    int h_pagesize;
    int t_shmlba, h_shmlba, m_shmlba;
    size_t t_len, h_len, m_len;

    /* shmat pointers are always untagged */""",
    """abi_ulong target_shmat(CPUArchState *cpu_env, int shmid,
                       abi_ulong shmaddr, int shmflg)
{
    CPUState *cpu = env_cpu(cpu_env);
    struct shmid_ds shm_info;
    int ret;
    int h_pagesize;
    int t_shmlba, h_shmlba, m_shmlba;
    size_t t_len, h_len, m_len;

#ifdef CONFIG_FREEBSD
    /* FreeBSD SHM_REMAP overlaps Linux SHM_RDONLY and SHM_RND bit values. */
    return -TARGET_ENOSYS;
#endif

    /* shmat pointers are always untagged */""",
)
replace_once(
    source_dir,
    "linux-user/mmap.c",
    """    /* Translate for some architectures which have different MADV_xxx values */
    switch (advice) {
    case TARGET_MADV_DONTNEED:      /* alpha */
        advice = MADV_DONTNEED;
        break;
    case TARGET_MADV_WIPEONFORK:    /* parisc */
        advice = MADV_WIPEONFORK;
        break;
    case TARGET_MADV_KEEPONFORK:    /* parisc */
        advice = MADV_KEEPONFORK;
        break;
    /* all other MADV_xxx values are the same across architectures */
    }""",
    """    /* Translate guest advice only where the host syscall needs it. */
    if (advice == TARGET_MADV_DONTNEED) {
        advice = MADV_DONTNEED;
    }""",
)
replace_once(
    source_dir,
    "linux-user/mmap.c",
    """    switch (advice) {
    case MADV_NORMAL:
    case MADV_RANDOM:
    case MADV_SEQUENTIAL:
    case MADV_WILLNEED:
    case MADV_DOFORK:
    case MADV_FREE:
    case MADV_COLD:
    case MADV_PAGEOUT:
        ret = 0; /* OK */
        break;
    case MADV_REMOVE:
        ret = -TARGET_EOPNOTSUPP;
        break;
    case MADV_DONTDUMP:
        page_set_flags(start, start + len - 1, PAGE_DONTDUMP, 0);
        break;
    case MADV_DODUMP:
        page_set_flags(start, start + len - 1, 0, PAGE_DONTDUMP);
        break;
    case MADV_WIPEONFORK:
    case MADV_KEEPONFORK:
        ret = -TARGET_EINVAL;
        /* fall through */
    case MADV_DONTNEED:
        if (page_check_range(start, len, PAGE_PASSTHROUGH)) {
            ret = get_errno(madvise(g2h_untagged(start), len, advice));
            if ((advice == MADV_DONTNEED) && (ret == 0)) {
                page_reset_target_data(start, start + len - 1);
            }
        }
        break;
    case MADV_DONTFORK:
    case MADV_HWPOISON:
    case MADV_MERGEABLE:
    case MADV_UNMERGEABLE:
    case MADV_HUGEPAGE:
    case MADV_NOHUGEPAGE:
    case MADV_POPULATE_READ:
    case MADV_POPULATE_WRITE:""",
    """    switch (advice) {
    case TARGET_MADV_NORMAL:
    case TARGET_MADV_RANDOM:
    case TARGET_MADV_SEQUENTIAL:
    case TARGET_MADV_WILLNEED:
    case TARGET_MADV_DOFORK:
    case TARGET_MADV_FREE:
    case TARGET_MADV_COLD:
    case TARGET_MADV_PAGEOUT:
        ret = 0; /* OK */
        break;
    case TARGET_MADV_REMOVE:
        ret = -TARGET_EOPNOTSUPP;
        break;
    case TARGET_MADV_DONTDUMP:
        page_set_flags(start, start + len - 1, PAGE_DONTDUMP, 0);
        break;
    case TARGET_MADV_DODUMP:
        page_set_flags(start, start + len - 1, 0, PAGE_DONTDUMP);
        break;
    case TARGET_MADV_WIPEONFORK:
    case TARGET_MADV_KEEPONFORK:
        ret = -TARGET_EINVAL;
#ifdef CONFIG_FREEBSD
        break;
#else
        /* fall through */
#endif
    case MADV_DONTNEED:
        if (page_check_range(start, len, PAGE_PASSTHROUGH)) {
            ret = get_errno(madvise(g2h_untagged(start), len, advice));
            if ((advice == MADV_DONTNEED) && (ret == 0)) {
                page_reset_target_data(start, start + len - 1);
            }
        }
        break;
    case TARGET_MADV_DONTFORK:
    case TARGET_MADV_HWPOISON:
    case TARGET_MADV_MERGEABLE:
    case TARGET_MADV_UNMERGEABLE:
    case TARGET_MADV_HUGEPAGE:
    case TARGET_MADV_NOHUGEPAGE:
    case TARGET_MADV_POPULATE_READ:
    case TARGET_MADV_POPULATE_WRITE:""",
)


def guard_errno_entries(root: Path) -> None:
    """Skip errno names the FreeBSD host libc does not expose."""
    path = root / "linux-user/errnos.c.inc"
    source = path.read_text(encoding="utf-8")
    marker = "/* QEMU_FREEBSD_ERRNO_GUARDS */"
    if marker in source:
        raise SystemExit("FreeBSD errno guards already applied")

    lines = []
    guarded = 0
    for line in source.splitlines():
        match = re.fullmatch(r"E\(([A-Z0-9_]+)\)", line)
        if match:
            lines.extend((f"#ifdef {match.group(1)}", line, "#endif"))
            guarded += 1
        else:
            lines.append(line)

    if guarded < 60:
        raise SystemExit(f"unexpected errno table shape: guarded {guarded} entries")
    path.write_text(marker + "\n" + "\n".join(lines) + "\n",
                    encoding="utf-8", newline="\n")


patch_freebsd_raw_syscalls(source_dir)
patch_freebsd_safe_syscalls(source_dir)
guard_errno_entries(source_dir)
