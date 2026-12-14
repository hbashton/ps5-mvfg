#!/usr/bin/env bash
set -euo pipefail

repo="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
sdk="${PS5_PAYLOAD_SDK:-$repo/toolchain/ps5-payload-sdk}"
out="${1:-$repo/toolchain/native-x86/ps5-linux-native-probe.elf}"
mkdir -p "$(dirname -- "$out")"

"$sdk/bin/prospero-clang" \
    -target x86_64-sie-ps5 \
    -std=c11 -O2 -Wall -Wextra -Werror \
    -o "$out" \
    "$repo/toolchain/native-x86/ps5-linux-native-probe.c" \
    -lkernel_sys -lpthread -lkernel

readelf -h "$out" > "$out.header.txt"
grep -F 'Class:                             ELF64' "$out.header.txt"
grep -F 'Machine:                           Advanced Micro Devices X86-64' "$out.header.txt"
readelf -d "$out" > "$out.dynamic.txt"
sha256sum "$out" > "$out.sha256.txt"
printf 'PS5 native x86-64 syscall probe: %s\n' "$out"
