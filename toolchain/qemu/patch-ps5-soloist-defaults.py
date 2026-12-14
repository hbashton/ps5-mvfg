#!/usr/bin/env python3
"""Give the PS5 QEMU payload its fixed, console-local Soloist launch config."""

from __future__ import annotations

import pathlib
import sys


MARKER = "/* GTA6-FM: run the console-local PipeWire and Soloist modes. */"
ANCHOR = "int main(int argc, char **argv, char **envp)\n{\n"
DEFAULTS = "\n".join((
    "    /* elfldr supplies no guest command line; a private mode file selects",
    "     * either the local PipeWire sink service or the Soloist Connect client. */",
    "    static char launch_mode[16];",
    "    static char soloist_api_key[4096];",
    '    static char guest_library_path[] = "LD_LIBRARY_PATH=/usr/lib:/usr/lib64:/usr/lib/x86_64-linux-gnu:/lib:/lib64:/lib/x86_64-linux-gnu";',
    "    static char *pipewire_argv[] = {",
    '        "qemu-x86_64-ps5",',
    '        "-L", "/data/gta6-fm/spotify/rootfs",',
    '        "-0", "/usr/bin/pipewire",',
    '        "-E", "HOME=/data/gta6-fm/spotify/auth",',
    '        "-E", "XDG_RUNTIME_DIR=/data/gta6-fm/spotify/auth/run",',
    '        "-E", "XDG_CONFIG_HOME=/data/gta6-fm/spotify/auth/config",',
    '        "-E", "XDG_DATA_HOME=/data/gta6-fm/spotify/auth/data",',
    '        "-E", "XDG_CACHE_HOME=/data/gta6-fm/spotify/auth/cache",',
    '        "-E", "PIPEWIRE_CONFIG_DIR=/opt/gta6fm/pipewire",',
    '        "-E", "ALSA_CONFIG_PATH=/opt/gta6fm/asound.conf",',
    '        "-E", "ALSA_PLUGIN_DIR=/opt/gta6fm/alsa-lib",',
    '        "-E", guest_library_path,',
    '        "/data/gta6-fm/spotify/rootfs/usr/bin/pipewire",',
    '        "-c", "/opt/gta6fm/pipewire/pipewire.conf",',
    "        NULL,",
    "    };",
    "    static char *soloist_argv[] = {",
    '        "qemu-x86_64-ps5",',
    '        "-L", "/data/gta6-fm/spotify/rootfs",',
    '        "-0", "/opt/spotify/soloist",',
    '        "-E", "HOME=/data/gta6-fm/spotify/auth",',
    '        "-E", "XDG_RUNTIME_DIR=/data/gta6-fm/spotify/auth/run",',
    '        "-E", "XDG_CONFIG_HOME=/data/gta6-fm/spotify/auth/config",',
    '        "-E", "XDG_DATA_HOME=/data/gta6-fm/spotify/auth/data",',
    '        "-E", "XDG_CACHE_HOME=/data/gta6-fm/spotify/auth/cache",',
    '        "-E", guest_library_path,',
    '        "/data/gta6-fm/spotify/rootfs/opt/spotify/soloist",',
    '        "--device-name", "GTA6-FM",',
    '        "--api-key", soloist_api_key,',
    '        "--data-dir", "/data/gta6-fm/spotify/auth/session",',
    '        "--cache-dir", "/data/gta6-fm/spotify/auth/cache/soloist",',
    '        "--ws", "127.0.0.1:49327",',
    '        "--pipewire-device", "GTA6-FM",',
    "        NULL,",
    "    };",
    "    int runtime_fd = open(\"/data/gta6-fm/spotify/auth/runtime-mode\",",
    "                            O_RDONLY | O_CLOEXEC | O_NOFOLLOW);",
    "    struct stat runtime_info;",
    "    if (runtime_fd < 0 || fstat(runtime_fd, &runtime_info) != 0 ||",
    "        !S_ISREG(runtime_info.st_mode) || (runtime_info.st_mode & 0077) != 0 ||",
    "        runtime_info.st_size < 1 || runtime_info.st_size >= sizeof(launch_mode)) {",
    "        if (runtime_fd >= 0) close(runtime_fd);",
    '        fprintf(stderr, "GTA6-FM: invalid private Spotify runtime mode\\n");',
    "        return EXIT_FAILURE;",
    "    }",
    "    ssize_t mode_bytes = 0;",
    "    while ((size_t)mode_bytes < (size_t)runtime_info.st_size) {",
    "        ssize_t n = read(runtime_fd, launch_mode + mode_bytes,",
    "                         (size_t)runtime_info.st_size - (size_t)mode_bytes);",
    "        if (n < 0 && errno == EINTR) continue;",
    "        if (n <= 0) break;",
    "        mode_bytes += n;",
    "    }",
    "    close(runtime_fd);",
    "    if ((size_t)mode_bytes != (size_t)runtime_info.st_size) {",
    '        fprintf(stderr, "GTA6-FM: invalid private Spotify runtime mode\\n");',
    "        return EXIT_FAILURE;",
    "    }",
    "    while (mode_bytes > 0 && (launch_mode[mode_bytes - 1] == '\\n' ||",
    "                             launch_mode[mode_bytes - 1] == '\\r'))",
    "        launch_mode[--mode_bytes] = '\\0';",
    "    if (strcmp(launch_mode, \"pipewire\") == 0) {",
    "        argc = (int)(sizeof(pipewire_argv) / sizeof(pipewire_argv[0])) - 1;",
    "        argv = pipewire_argv;",
    "    } else if (strcmp(launch_mode, \"soloist\") == 0) {",
    '        int key_fd = open("/data/gta6-fm/spotify/auth/soloist-api-key",',
    '                          O_RDONLY | O_CLOEXEC | O_NOFOLLOW);',
    "        struct stat key_info;",
    "        if (key_fd < 0 || fstat(key_fd, &key_info) != 0 ||",
    "            !S_ISREG(key_info.st_mode) || (key_info.st_mode & 0077) != 0 ||",
    "            key_info.st_size < 1 || key_info.st_size >= sizeof(soloist_api_key)) {",
    "            if (key_fd >= 0) close(key_fd);",
    '            fprintf(stderr, "GTA6-FM: missing or insecure Soloist API key file\\n");',
    "            return EXIT_FAILURE;",
    "        }",
    "        ssize_t key_bytes = 0;",
    "        while ((size_t)key_bytes < (size_t)key_info.st_size) {",
    "            ssize_t n = read(key_fd, soloist_api_key + key_bytes,",
    "                             (size_t)key_info.st_size - (size_t)key_bytes);",
    "            if (n < 0 && errno == EINTR) continue;",
    "            if (n <= 0) break;",
    "            key_bytes += n;",
    "        }",
    "        close(key_fd);",
    "        if ((size_t)key_bytes != (size_t)key_info.st_size) {",
    '            fprintf(stderr, "GTA6-FM: invalid Soloist API key file\\n");',
    "            return EXIT_FAILURE;",
    "        }",
    "        while (key_bytes > 0 && (soloist_api_key[key_bytes - 1] == '\\n' ||",
    "                                soloist_api_key[key_bytes - 1] == '\\r'))",
    "            soloist_api_key[--key_bytes] = '\\0';",
    "        if (key_bytes <= 0) {",
    '            fprintf(stderr, "GTA6-FM: invalid Soloist API key file\\n");',
    "            return EXIT_FAILURE;",
    "        }",
    "        for (ssize_t i = 0; i < key_bytes; i++) {",
    "            if (soloist_api_key[i] == '\\0' || soloist_api_key[i] == '\\n' ||",
    "                soloist_api_key[i] == '\\r') {",
    '                fprintf(stderr, "GTA6-FM: invalid Soloist API key file\\n");',
    "                return EXIT_FAILURE;",
    "            }",
    "        }",
    "        argc = (int)(sizeof(soloist_argv) / sizeof(soloist_argv[0])) - 1;",
    "        argv = soloist_argv;",
    "    } else {",
    '        fprintf(stderr, "GTA6-FM: unknown Spotify runtime mode\\n");',
    "        return EXIT_FAILURE;",
    "    }",
    "",
)) + "\n"


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {pathlib.Path(sys.argv[0]).name} linux-user/main.c", file=sys.stderr)
        return 2

    source = pathlib.Path(sys.argv[1])
    text = source.read_text(encoding="utf-8")
    if MARKER in text:
        required = (
            '"/data/gta6-fm/spotify/auth/runtime-mode"',
            '"/data/gta6-fm/spotify/auth/soloist-api-key"',
            '"--ws", "127.0.0.1:49327"',
            '"--pipewire-device", "GTA6-FM"',
            '"/data/gta6-fm/spotify/rootfs/usr/bin/pipewire"',
            'static char guest_library_path[] = "LD_LIBRARY_PATH=',
        )
        if text.count(MARKER) != 1 or any(text.count(item) != 1 for item in required):
            print("partial PS5 Soloist defaults patch", file=sys.stderr)
            return 1
        return 0

    if text.count(ANCHOR) != 1:
        print("unexpected pinned QEMU linux-user/main.c layout", file=sys.stderr)
        return 1

    patched = text.replace(ANCHOR, ANCHOR + f"    {MARKER}\n" + DEFAULTS, 1)
    source.write_text(patched, encoding="utf-8", newline="\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
