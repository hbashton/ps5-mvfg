# Soloist audio handoff

This directory contains the small Linux ALSA endpoint that connects the
Soloist Pulse-to-ALSA shim to GTA6-FM's loopback PCM listener. Soloist remains
responsible for Spotify authentication, network playback, jitter buffering,
and decoding. This adapter accepts only 44.1 kHz stereo S16LE from ALSA's
`plug` converter, then forwards bounded G6SP frames to `127.0.0.1:49328`.

The audio callback only copies into a fixed 16,384-frame single-producer,
single-consumer ring. A dedicated worker owns the loopback socket, reconnects
when GTA6-FM is not listening, and sends format, pause, resume, flush, and PCM
frames. Socket writes never run on the ALSA transfer callback. The existing
GTA6-FM provider performs its own bounded parsing and feeds the existing
44.1-to-48 kHz conversion stage and single game audio sink.

Build and run the deterministic host loopback test on Linux with ALSA
development headers installed:

```sh
make -C native/gta6-fm/spotify-daemon/alsa test
```

Install `build/libasound_module_pcm_gta6fm.so` into the target's ALSA plugin
directory, and merge `alsa/asound.conf` into the Soloist process's ALSA
configuration. Configure the Soloist Pulse shim to open `gta6fm`; the ALSA
`plug` layer converts its FLOAT32 stream to this endpoint's fixed S16LE format.
Start GTA6-FM first so its loopback listener is available. If it is not ready,
the adapter retries without blocking Soloist's audio callback.

This endpoint assumes Soloist and GTA6-FM share the same local network
namespace, and that the Soloist binary and Linux ALSA libraries are available
to the runtime. The current GitHub workflow validates this adapter on Ubuntu
and builds GTA6-FM for PS5; it does not establish that a Linux Soloist binary
or its ALSA plugin can execute inside Orbis. A separate PS5 daemon launcher
and runtime compatibility layer are still required for on-console playback.
