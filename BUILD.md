# Building ps5-mvfg

This is research code for a jailbroken PS5. There is no one-command build: the payload links a PS5 Vulkan driver
(included here) and is compiled with a PS5 payload SDK and LLVM toolchain that you must supply yourself. This file
lists every piece, what is in the repo, and the build order.

## License

The PS5 Vulkan driver in `driver/` is **GPL-3.0-or-later**, `Copyright (C) 2026 Mihawk-99`. Because the payload
links it, the combined work is GPL-3.0 as well; the repo ships under **GPL-3.0-or-later** (see `LICENSE`). Keep the
per-file `Copyright` / `SPDX-License-Identifier` headers intact in anything you redistribute.

## What is in the repo

| Part | Where | Notes |
|---|---|---|
| The payload (launch hook, loader, module) | `native/` | the code this project is about |
| PS5 Vulkan driver — source | `driver/*.c`, `driver/*.h`, `driver/Makefile` | 27 files, GPL-3.0 (Mihawk-99). A Mesa-derived Vulkan driver |
| PS5 Vulkan driver — prebuilt archives | `driver/prebuilt/lib/*.a`, `.../mesa-util/*.o` | ~46 MB; what the module links. Build from `driver/` on firmware 13.00 |
| LSFG frame-gen backend | `third_party/lsfg-vk/` | GPL-3.0, **third-party** (lsfg-vk + Eden Emulator Project), not this project's code |
| FSR 3.1 shaders | `native/m3b3/fsr3/` | MIT, adapted from AMD `FidelityFX-SDK` (`native/m3b3/fsr3/README.md`) |
| VKLoader + VMA | `native/m3b3/vkloader/` | the Vulkan loader shim and AMD VMA (MIT) |
| ps5-native-tool source | `native/tool/` | the module's SCE link step |
| GTA6-FM companion | `native/gta6-fm/` | radio backend vendored from the recorded upstream commit; built as a separate `gta6fm.elf` |

The `mesa-util` objects (`u_thread.o`, `anon_file.o`, `os_file.o`) are compiled from **Mesa** (MIT); the driver is
derived from Mesa.

## What you must supply

None of these are ours to redistribute — get them from their own sources and point the build at them:

1. **A PS5 payload SDK + LLVM 22**, for the payload (`native/one/build.sh`). It expects
   `PS5_PAYLOAD_SDK=$HOME/rps5/toolchain/ps5-payload-sdk` and `LLVM_BIN=$HOME/rps5/toolchain/LLVM-22.1.8-Linux-X64/bin`
   (override both).
2. **The module toolchain**, for `native/m3b3/build-m3b3c.sh`: a prospero `clang++`/`ld.lld`/`llvm-objcopy` (the
   scripts default to the `-18` toolchain and `sdk285`; override `CC`, `LLD`, `OBJCOPY`, `PS5_PAYLOAD_SDK`).
3. **Vulkan headers** (Khronos) at `VULKAN_INC` (default `$HOME/build-328/3rdparty/vulkan/include`). VKLoader + VMA
   (AMD, MIT) are in the repo (`native/m3b3/vkloader/`), staged by `native/m3b3/setup.sh`.
4. **Lossless Scaling 3.2.2.0** — your own `Lossless.dll`, for the module's shaders. Put it at the repo root (the
   module build reads `$LOSSLESS_DLL`, default `<repo>/Lossless.dll`). It is a paid app; it is never committed.

The **LSFG backend sources** are now in the repo (`third_party/lsfg-vk/`, GPL-3.0, third-party); `setup.sh` uses
them automatically unless you override `LSFG_REF`.

## Build order

```bash
# 0. the SCE link tool (needs clang++ with C++20)
clang++ -O2 -std=c++20 native/tool/*.cpp -lz -o /tmp/g6mod/ps5-native-tool

# 1. the in-game module (links driver/prebuilt by default; set VK to use your own driver build;
#    G6_FSR3=1 is on by default with G6_MVFG=1 — pass G6_FSR3=0 to omit FSR3)
G6_MULTIGEN=1 G6_INLINE=1 G6_MVFG=1 bash native/m3b3/build-m3b3c.sh

# 2. the one-file payload (VARIANT=120 or 60; add TESTER=1 and/or DIAG=1 as needed)
VARIANT=120 bash native/one/build.sh

# base PS5: no 1.25 GiB device-memory pool next to the game (docs/base-ps5-11.40)
SF_POOL_BYTES=0 TESTER=1 VARIANT=120 bash native/one/build.sh
```

### Building without the owner's local paths

`toolchain/` holds a reproducible local setup (tried on Linux with LLVM 23 as the host compiler; the module it builds
has the same layout and import tables as the one built with LLVM 18, and runs on the console):

```bash
bash toolchain/setup.sh                      # downloads the two payload SDKs, makes the AGC link stubs, builds ps5-native-tool
PS5SX2=/path/to/PS5SX2 bash toolchain/build-all.sh   # module + GTA6-FM + one-shot + native/auto/ps5-fg-auto-tester.elf
```

`PS5SX2` is a checkout of the PS5SX2 repository (its `ps5/proto/native/tooling`, `ehframe.ld` and Vulkan headers are
used). `toolchain/env.sh` exports the same settings for running the individual scripts by hand. Without `~/rps5`,
`native/one/build.sh` uses `toolchain/ps5-payload-sdk` and the host's LLVM by itself.

To build only the loader, without the module toolchain, take the module out of an existing payload:

```bash
MODULE_FROM=/path/to/ps5-fg-tester.elf VARIANT=120 TESTER=1 bash native/one/build.sh
```

The module build (`build-m3b3c.sh` → `setup.sh` → `build-lsfg.sh`) links the driver from `$VK`. By default `$VK` is
the owner's local `~/drv-203/ps5vk-133r57b-dbg` if present, otherwise this repo's `driver/prebuilt`. Set `VK` to
point at a driver you built yourself.

## GTA6-FM integration

This checkout starts from stock MVFG v0.9 and includes the GTA6-FM source in `native/gta6-fm/`. MVFG owns the FM
settings screen and draws it through its existing menu compositor. The GTA6-FM companion remains a separate payload:
it injects the game's Custom radio station, streams audio, detects the active game radio state, and accepts bounded
commands through the versioned bridge in `native/fm_bridge.h`.

`toolchain/build-all.sh` builds `native/gta6-fm/gta6fm.elf`, the one-shot tester, and
`native/auto/ps5-fg-auto-tester.elf` (an auto-launcher embedding that exact MVFG build). To build just the FM
companion, use `make -C native/gta6-fm SDK="$(pwd)/toolchain/ps5-payload-sdk"` after `toolchain/setup.sh`. The
auto-launcher loads MVFG on game launches; load the GTA6-FM companion separately. The native FM screen becomes
available after both sides complete the v3 capability/heartbeat
handshake. Load MVFG before the companion; if the handshake is late, the FM backend retries while keeping its legacy
overlay disabled. **R1 + Down** opens or closes the native screen; use Up/Down to select, Left/Right to change playlist or volume, Cross to
pause or activate the selected row, and Circle to close.

### Spotify Connect provider

Spotify is a provider in the same GTA6-FM player and audio path. It uses Spot5's native Connect pairing flow: start
the companion with the PS5 ELF loader listening on port 9021, then pair “GTA6-FM” from the Spotify app on a phone
on the same network. The pairing helper is a small PS5 payload loaded by the companion; there is no PC helper,
browser host, or retail Spotify PS5 app requirement. Spotify Premium is required. The player requests only OGG
Vorbis 320 kbps and does not fall back to 96 kbps; contexts with no available 320 kbps tracks stop with a clear
Premium requirement message.

Open the MVFG FM page and use the Playlist row to open the source picker. It lists station entries from
`stations.txt`, saved Spotify favorites, then recent Spotify album/playlist contexts. If Spotify's recent shelf has
only tracks, GTA6-FM fetches their album metadata and keeps each album's first occurrence in the shelf order; that
first occurrence is treated as the album's newest timestamp. The recent list is bounded to 16 contexts and refreshes
only on menu open or Refresh. Triangle removes a station after confirmation or removes a Spotify favorite locally;
it never deletes Spotify content.

The Connect login blob is stored separately at `/data/gta6-fm/spotify/credentials.json` with mode 0600 in a 0700
directory; favorites are stored at `/data/gta6-fm/spotify/favorites.txt`. Rejected credentials clear the saved login
and return the menu to pairing. These file permissions protect the files within the PS5 account sandbox; the PS5
homebrew path used here does not provide an app-accessible hardware credential vault.

Connect networking, token refresh, queue resolution, and Vorbis decoding run on the Spotify provider worker. Decoded
stereo signed 16-bit PCM crosses a bounded eight-block ring and the existing radio worker remains the sole audio
sink producer. The provider requests 44.1 kHz output and uses GTA6-FM's existing resampler once to match the sink's
48 kHz stereo format. Audio goes through the existing PS5/SceShellUI sink; CSpot's Tremor Vorbis decoder runs on
the CPU, so this does not provide hardware-accelerated Vorbis decoding. There are no effects, crossfades, loudness
normalization, or mixing in the Spotify path.

Automatic pause follows the game state: playback is allowed only while the player is in a vehicle, the game radio is
on, and GTA6-FM's Custom station is selected. Turning the game radio off, choosing another station, leaving the
vehicle, suspending GTA VI on the PS5 home screen, or losing a valid game-state read pauses the stream. The user pause
control remains independent.

In MVFG mode, GTA6-FM installs a relocated, clone-aware audio hook at the known game call site. It bypasses the
game's original audio helper only when that helper is processing GTA6-FM's isolated Custom station clone; all other
stations follow the original call path. The hook uses free bytes below MVFG's reserved cave range and does not write
MVFG's shared flags or counters. If the station clone is invalid, the expected game bytes have changed, or no safe
cave is available, it leaves the hook site untouched and logs that the original station audio may overlap.

In MVFG coexistence mode, GTA6-FM's legacy menu and widget drawing are disabled so they cannot enter the old overlay
path. The native MVFG menu currently exposes playback, playlist, volume, shuffle, and library refresh controls; the
FM widget is not rendered by this integration.

## Rebuilding the driver

`driver/` is the full driver source. Compiling it into the archives needs its own tree (Mesa build system, the PS5
graphics compiler, SDK bits) which is large and not included; the prebuilt archives in `driver/prebuilt/` are there
so you can link the payload without that. If you want to rebuild the driver, start from `driver/Makefile` and the
Mesa-derived layout.

## Not included (and why)

- **The SDK / toolchain / Vulkan headers**: third-party or SDK material, not ours to ship.
- **`Lossless.dll`**: a paid app.
- **The full driver build tree** (~11 GB) and frame captures: too large and not needed to link the payload.
