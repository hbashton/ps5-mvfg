# Spotify Soloist runtime on PS5

## Runtime flow

GTA6-FM starts the PS5 QEMU Linux-user payload from its background worker by
streaming the ELF to the local elfldr on port `9021`. It launches two QEMU
instances in sequence:

1. PipeWire starts with one fixed ALSA sink named `GTA6-FM`. GTA6-FM waits for
   PipeWire's private Unix socket before continuing.
2. Spotify Soloist starts as a Spotify Connect receiver and routes output to
   that PipeWire sink. The phone selects `GTA6-FM` from Spotify's device list
   and controls playback.

The controller hook and MVFG render thread never perform file, OAuth, REST, or
socket work. Provider audio and control workers use bounded buffers and
localhost sockets. The PCM route is PipeWire to the GTA6-FM ALSA plugin to the
provider's bounded handoff ring and the existing game audio sink.

This Connect setup uses phone pairing and a Spotify developer device API key;
it is not the earlier browser OAuth/PKCE design. Spotify Premium and a
Spotify for Developers account are required to set up Soloist. Use a Premium
account for the connected session as required by this project. Spotify's own
Soloist documentation says Free accounts can also connect after setup, and its
documented `auth_state` reports login/activity but not subscription tier. The
provider therefore cannot technically reject a Free account; the Premium
requirement is shown as a user policy, not a verified entitlement check.
GTA6-FM does not include the Soloist binary or the user-specific key.

## Files on the console

Download the `Build PS5 QEMU Linux-user` artifact and the integrated build
artifact. Copy `qemu-x86_64-ps5.elf` into the directory below. Extract
`soloist-rootfs.tar.xz` into `rootfs/`; that archive already includes Ubuntu
Noble amd64 runtime packages, PipeWire, the GTA6-FM ALSA bridge plugin, the
PipeWire and ALSA configuration, and CA certificates. The build intentionally
does not include Spotify's Soloist executable or an API key. Download the
official Linux x86-64 executable from [Spotify Soloist Downloads and
Updates](https://developer.spotify.com/personal/documentation/soloist/reference/downloads-and-updates)
and place it as `rootfs/opt/spotify/soloist`. Spotify asks users to download
its binaries from that page and not redistribute them.

```text
/data/gta6-fm/spotify/
  qemu-x86_64-ps5.elf
  rootfs/
    usr/bin/pipewire
    opt/spotify/soloist
    opt/gta6fm/pipewire/pipewire.conf
    opt/gta6fm/asound.conf
    opt/gta6fm/alsa-lib/libasound_module_pcm_gta6fm.so
    ...PipeWire, SPA ALSA, ALSA, PulseAudio client, libc, libstdc++,
       and Soloist runtime libraries...
    etc/ssl/certs/...
  auth/
    soloist-api-key       # mode 0600, one line
    runtime-mode          # managed by GTA6-FM, mode 0600
    run/                  # PipeWire socket and runtime files
    config/
    data/
    cache/
    session/              # Soloist's pairing/session state
```

The generated rootfs contains the guest dynamic loader and standard libraries,
PipeWire client/server libraries, the PulseAudio client library, the C++
runtime, the ALSA SPA module, and their package dependencies. Its package list
and `ldd` reports are included in the QEMU artifact for inspection. The launch
environment searches the standard `/usr/lib`, `/usr/lib64`, and
`x86_64-linux-gnu` library directories. This matches the dependencies declared
by the pinned
[NixOS Soloist package](https://github.com/NixOS/nixpkgs/blob/bb8027958e04b3295f744d1fa82f80c6b90b8699/pkgs/by-name/so/soloist/package.nix),
which wraps Soloist with both PipeWire and PulseAudio client libraries. Keep
the rootfs on console storage under the GTA6-FM data directory.

Create a Spotify Soloist API key through the [Soloist dashboard](https://developer.spotify.com/dashboard/soloist),
following [Spotify's setup instructions](https://developer.spotify.com/personal/documentation/soloist/tutorials/getting-started),
then place it in `auth/soloist-api-key`. Spotify requires Premium to create
the key. The Soloist auth event does not expose the connected account's
subscription tier, so GTA6-FM cannot independently verify Premium on the
phone account.

At startup, GTA6-FM opens the key with `O_NOFOLLOW`, checks that it is a
regular file, and sets its mode to `0600`. The QEMU launcher reads it and
passes it to Soloist through the required `--api-key` argument. The key is not
compiled into the PS5 ELF or written to logs. Keep the `auth` directory
private (`0700`); Soloist session and pairing state are stored separately
under `auth/session`. Spotify's [Soloist overview](https://developer.spotify.com/personal/documentation/soloist/concepts/overview)
says each build expires 90 days after its build date. Replace the official
executable with a current build when it expires; keep the key and stored
pairing session private.

## Provider behavior and limits

Soloist's [documented WebSocket API](https://developer.spotify.com/personal/documentation/soloist/reference/websocket-api)
is bound to `127.0.0.1:49327`; PCM arrives on
`127.0.0.1:49328`. The provider pauses the Connect receiver when GTA6-FM's
existing game-state gate disallows playback, flushes queued PCM on source or
pause transitions, and sends track and artist metadata to the radio title
card. Previous and Next are sent through Soloist's local API. Playlist
selection and account-library browsing remain phone-side; Soloist's local API
does not provide GTA6-FM with a Spotify recent-playlists catalogue.

PipeWire is configured for one 44.1 kHz stereo S16 ALSA sink with channel
mixing and node resampling disabled. GTA6-FM performs its existing conversion
to the 48 kHz game sink. No equalizer, crossfade, loudness normalization, or
additional game-side audio mix is added by this route.

QEMU Linux-user uses software TCG translation for guest instructions. The
cross-build does not establish hardware-accelerated guest execution or
on-console performance. The workflow artifact also does not verify the
console's elfldr behavior, Linux rootfs compatibility, Spotify pairing, or
audible PCM; those require testing on the target PS5. Do not treat a successful
CI build as proof of console playback.
