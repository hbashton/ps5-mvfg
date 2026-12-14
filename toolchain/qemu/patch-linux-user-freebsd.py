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
