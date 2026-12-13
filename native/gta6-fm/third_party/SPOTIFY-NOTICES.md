# Spotify provider third-party notices

The Spotify provider includes code from Spot5 and Spot5's vendored CSpot/Bell
Connect implementation. Spot5 is GPL-3.0-or-later; its license is in
`spot5-home/LICENSE`. CSpot is GPL-3.0-or-later; its license and source
revision record are in `cspot/LICENSE.md` and `cspot/VERSION`.

The provider build also compiles these CSpot/Bell dependencies. Their license
texts remain beside the source where available:

| Component | License |
| --- | --- |
| nanopb | zlib |
| nlohmann/json | MIT |
| CivetWeb | MIT |
| Tremor integer Vorbis decoder | BSD-3-Clause |
| picohttpparser | MIT |
| tiny-AES-c | public domain / Unlicense |
| tinysvcmdns pairing responder | BSD-3-Clause |
| Mbed TLS 3.6.4, fetched by `build-spotify-deps.sh` | Apache-2.0 |

The Spot5 mDNS helper and Home page parser retain their GPL-3.0-or-later SPDX
headers. The PS5 payload SDK is supplied separately and is not vendored here.
