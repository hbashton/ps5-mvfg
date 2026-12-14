#!/usr/bin/env python3
"""Apply version-checked x86_64 FreeBSD signal compatibility changes to QEMU."""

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
    raise SystemExit("usage: patch-linux-user-freebsd-signals.py QEMU_SOURCE_DIR")

source_dir = Path(sys.argv[1])

replace_once(
    source_dir,
    "linux-user/include/host/x86_64/host-signal.h",
    """static inline uintptr_t host_signal_pc(host_sigcontext *uc)
{
    return uc->uc_mcontext.gregs[REG_RIP];
}

static inline void host_signal_set_pc(host_sigcontext *uc, uintptr_t pc)
{
    uc->uc_mcontext.gregs[REG_RIP] = pc;
}

static inline void *host_signal_mask(host_sigcontext *uc)
{
    return &uc->uc_sigmask;
}

static inline bool host_signal_write(siginfo_t *info, host_sigcontext *uc)
{
    return uc->uc_mcontext.gregs[REG_TRAPNO] == 0xe
        && (uc->uc_mcontext.gregs[REG_ERR] & 0x2);
}""",
    """static inline uintptr_t host_signal_pc(host_sigcontext *uc)
{
#ifdef CONFIG_FREEBSD
    return uc->uc_mcontext.mc_rip;
#else
    return uc->uc_mcontext.gregs[REG_RIP];
#endif
}

static inline void host_signal_set_pc(host_sigcontext *uc, uintptr_t pc)
{
#ifdef CONFIG_FREEBSD
    uc->uc_mcontext.mc_rip = pc;
#else
    uc->uc_mcontext.gregs[REG_RIP] = pc;
#endif
}

static inline void *host_signal_mask(host_sigcontext *uc)
{
    return &uc->uc_sigmask;
}

static inline bool host_signal_write(siginfo_t *info, host_sigcontext *uc)
{
#ifdef CONFIG_FREEBSD
    return uc->uc_mcontext.mc_trapno == 0xe
        && (uc->uc_mcontext.mc_err & 0x2);
#else
    return uc->uc_mcontext.gregs[REG_TRAPNO] == 0xe
        && (uc->uc_mcontext.gregs[REG_ERR] & 0x2);
#endif
}""",
)

replace_once(
    source_dir,
    "linux-user/signal.c",
    '#include "qemu/osdep.h"\n',
    '''#include "qemu/osdep.h"
#ifdef CONFIG_FREEBSD
#ifdef _NSIG
#undef _NSIG
#endif
#define _NSIG (SIGRTMAX + 1)
#ifndef SI_TKILL
#define SI_TKILL SI_LWP
#endif
#endif
''',
)

replace_once(
    source_dir,
    "linux-user/strace.c",
    '#include "qemu/osdep.h"\n',
    '''#include "qemu/osdep.h"
#ifdef CONFIG_FREEBSD
#ifndef SI_TKILL
#define SI_TKILL SI_LWP
#endif
#ifndef SI_SIGIO
#define SI_SIGIO (-5)
#endif
#endif
''',
)

replace_once(
    source_dir,
    "linux-user/signal-common.h",
    "#define MAKE_SIGNAL_LIST \\\n",
    """#ifdef CONFIG_FREEBSD
#define MAKE_SIG_ENTRY_SIGPWR
#else
#define MAKE_SIG_ENTRY_SIGPWR MAKE_SIG_ENTRY(SIGPWR)
#endif

#define MAKE_SIGNAL_LIST \\
""",
)

replace_once(
    source_dir,
    "linux-user/signal-common.h",
    "        MAKE_SIG_ENTRY(SIGPWR) \\\n",
    "        MAKE_SIG_ENTRY_SIGPWR \\\n",
)

replace_once(
    source_dir,
    "linux-user/signal.c",
    "            tinfo->_sifields._sigchld._utime = info->si_utime;\n"
    "            tinfo->_sifields._sigchld._stime = info->si_stime;",
    """#ifdef CONFIG_FREEBSD
            tinfo->_sifields._sigchld._utime = 0;
            tinfo->_sifields._sigchld._stime = 0;
#else
            tinfo->_sifields._sigchld._utime = info->si_utime;
            tinfo->_sifields._sigchld._stime = info->si_stime;
#endif""",
)

replace_once(
    source_dir,
    "linux-user/signal.c",
    "            tinfo->_sifields._sigpoll._fd = info->si_fd;",
    """#ifdef CONFIG_FREEBSD
            tinfo->_sifields._sigpoll._fd = 0;
#else
            tinfo->_sifields._sigpoll._fd = info->si_fd;
#endif""",
)
