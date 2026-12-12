#!/bin/bash
# Build the in-game module, GTA6-FM companion, one-shot tester, and matching auto-launcher with the local toolchain
# (toolchain/setup.sh first; PS5SX2=<checkout> in the environment).
set -euo pipefail
TC="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"; REPO="$TC/.."; M3="$REPO/native/m3b3"
(
  . "$TC/env.sh"
  export G6_MULTIGEN=1 G6_INLINE=1 G6_MVFG=1
  bash "$M3/gen_mvfg_spv_h.sh"
  bash "$M3/setup.sh" > /dev/null
  bash "$M3/build-lsfg.sh" > "$TC/module-build.log" 2>&1 || { tail -20 "$TC/module-build.log"; exit 1; }
  cp /tmp/g6mod/lsfg/mod-native.elf "$M3/vk.bin"
  (cd "$M3" && "$LLD" -m elf_x86_64 -r -b binary -o vk_blob.o vk.bin)
  make -C "$REPO/native/gta6-fm" SDK="$TC/ps5-payload-sdk" all
  file_size() { stat -c %s "$1" 2>/dev/null || stat -f %z "$1"; }
  sha256_short() { (sha256sum "$1" 2>/dev/null || shasum -a 256 "$1") | cut -c1-8; }
  echo "module $(sha256_short "$M3/vk.bin") ($(file_size "$M3/vk.bin") bytes)"
  # Build the launch payload and the auto-loader that embeds that exact payload.
  PS5_PAYLOAD_SDK="$TC/ps5-payload-sdk" VARIANT=120 TESTER=1 bash "$REPO/native/one/build.sh" | tail -1
  PS5_PAYLOAD_SDK="$TC/ps5-payload-sdk" PAYLOAD="$REPO/native/one/ps5-fg-tester.elf" \
    bash "$REPO/native/auto/build.sh" | tail -1
)
