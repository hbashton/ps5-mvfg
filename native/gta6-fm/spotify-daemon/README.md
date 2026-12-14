# Spotify Soloist audio handoff

GTA6-FM's Soloist provider receives decoded PCM from the Spotify Soloist
Connect client through the PS5-local PipeWire and ALSA bridge. Soloist owns
Spotify authentication, network playback, jitter buffering, and decoding. The
audio route is:

```text
Spotify Connect -> Soloist -> PipeWire -> GTA6-FM ALSA PCM plugin
              -> bounded localhost PCM ring -> existing GTA6-FM audio sink
```

The ALSA endpoint accepts 44.1 kHz stereo S16LE and forwards bounded G6SP
frames to `127.0.0.1:49328`. Its callback copies into a fixed 16,384-frame
single-producer/single-consumer ring; a dedicated worker owns the socket and
reconnects when GTA6-FM is not listening. The existing GTA6-FM provider parses
the frames and uses its existing 44.1-to-48 kHz resampling stage and single
game audio sink. The controller hook and MVFG render thread do not perform
Spotify I/O or file operations.

Build and run the deterministic host loopback test on Linux with ALSA
development headers installed:

```sh
make -C native/gta6-fm/spotify-daemon/alsa test
```

The integrated GitHub build also checks the pinned
[`alsa_soloist_connect` Pulse shim](https://github.com/foonerd/alsa_soloist_connect/tree/b39e14b95d537a55a942166667d0ad737b2d8873)
and packages a Linux x86-64 bridge bundle. That shim is retained as a separate
host-side experiment; the current PS5 launcher uses Soloist's PipeWire output
directly and does not preload the Pulse shim.

The PS5 QEMU workflow packages the QEMU payload, PipeWire configuration, ALSA
configuration, runtime notes, and build evidence. The Linux rootfs, Soloist
binary, and user-specific Spotify developer API key are supplied by the
console owner and are not included in the repository or artifact. See
[PS5-RUNTIME.md](PS5-RUNTIME.md) for the exact console paths and setup
assumptions.

The QEMU result is a cross-build, not proof that the full Linux userland,
Connect pairing, or PCM route works on Orbis. Validate those parts on the PS5
before treating playback as verified.
