<p align="center">
  <img src="https://img.shields.io/badge/PS5-Jailbreak_6.02-blue?style=for-the-badge&logo=playstation&logoColor=white" alt="PS5 Jailbreak">
  <img src="https://img.shields.io/badge/GTA_VI-Custom_Radio-orange?style=for-the-badge" alt="GTA VI">
  <img src="https://img.shields.io/badge/MVFG-HDR_Overlay-purple?style=for-the-badge" alt="MVFG">
</p>

<h1 align="center">GTA6-FM v3.0</h1>

<p align="center">
  <b>Custom internet radio & local music player for GTA VI on jailbroken PS5</b><br>
  <i>Custom radio backend controlled from MVFG 0.9's native menu</i>
</p>

---

## MVFG 0.9 integrated build in this checkout

See [`../../BUILD.md`](../../BUILD.md) for the integrated architecture and build steps. MVFG owns the FM settings
menu; `native/gta6-fm/gta6fm.elf` is still a separate companion payload. The ELFs in `release/` are upstream
prebuilt artifacts and do not contain this checkout's v3 bridge or native MVFG menu integration. Build from source
for this integration.

The feature listings and standalone overlay details below are inherited from upstream GTA6-FM. In this integrated
build, use the controller mappings and deployment steps below; the FM settings menu is drawn by MVFG.

## What It Does

GTA6-FM injects a **Custom** station into GTA VI's radio wheel and streams local or internet audio. In this integrated
build, MVFG 0.9 renders the compact radio settings page and sends playback commands through the v3 bridge. The older
GTA6-FM overlay menu is kept out of the coexistence path.

**No game files are modified.** Everything runs in memory and is gone on reboot.

## Features

### Audio
| | |
|---|---|
| **Local Music** | MP3, FLAC, WAV, OGG from `/data/gta6-fm/` and USB drives |
| **Internet Radio** | HTTP streams (Icecast, Shoutcast) via `stations.txt` |
| **M3U Playlists** | Drop `.m3u` files into the data directory |
| **Loudness Normalization** | Per-track LUFS leveling (default -12 LUFS) |
| **Band-Limited Resampler** | Windowed-sinc Kaiser resampling to 48 kHz — no aliasing |
| **Gapless Playback** | Seamless transitions between tracks |
| **Resume Playback** | Remembers last category and track across restarts |

### Legacy HDR Overlay (disabled in this integrated build)
| | |
|---|---|
| **Premultiplied RGBA Canvas** | 512x1024, composited into MVFG's render pipeline |
| **HDR 2:10:10:10 Output** | Native tile-ordered HDR matching the game display |
| **Now Playing Widget** | Floating mini-display with track info and EQ visualizer |
| **Three-Tab Menu** | Folders / Tracks / Settings |
| **Track Browser** | Smooth-scrolling list with cover art, playing indicator (EQ bars), favorite stars |
| **Cover Art** | Per-track thumbnails, category icons, embedded radio icon |
| **Themes** | Custom color themes from `/data/gta6-fm/themes/` |

### Game Integration
| | |
|---|---|
| **Radio Wheel** | Custom station in the GTA VI radio wheel with live song names |
| **Controller Input** | Full DualSense support through MVFG bridge |
| **Coexistence** | Game audio and FM audio play simultaneously |

### Controller Mappings
| Combo | Action |
|-------|--------|
| **R1 + Down** | Open or close the MVFG FM page |
| **Up / Down** | Select a row |
| **Left / Right** | Change playlist or volume |
| **Cross** | Toggle pause or activate the selected row |
| **Circle** | Close the FM page |

## Quick Start

### Requirements

- PS5 with jailbreak (goldHEN or equivalent)
- MVFG v0.9 built from this repository (`native/auto/ps5-fg-auto-tester.elf` for auto launch, or `native/one/ps5-fg-tester.elf` for one-shot loading)
- GTA6-FM companion built from this repository (`native/gta6-fm/gta6fm.elf`)
- ELF loader on port 9021
- GTA VI running
- [PS5 Payload SDK](https://github.com/john-tornblom/ps5-payload-sdk) (for building from source)

### Build & Send

```bash
make SDK=/path/to/PS5_PayloadSDK
make send PS5_IP=<your-ps5-ip>
```

### Deploy

Load MVFG first, then launch GTA VI and send the GTA6-FM companion:

```bash
# 1. Send the auto-launcher once, before launching GTA VI (use the one-shot payload instead if preferred)
cat native/auto/ps5-fg-auto-tester.elf | nc -w5 <PS5_IP> 9021

# 2. Launch GTA VI and wait for MVFG to start, then send the FM companion
echo 'kill' | nc -w2 -u <PS5_IP> 9112
sleep 2
cat native/gta6-fm/gta6fm.elf | nc -w5 <PS5_IP> 9021
```

For one-shot MVFG, send `native/one/ps5-fg-tester.elf` each game launch instead of the auto-launcher. The ELFs in
`release/` are the old upstream builds and are not compatible with this integration. Default: PS5 IP `10.0.0.196`,
payload port `9021`, control port `9112`.

### Play

1. Start GTA VI
2. Start MVFG, then send the FM companion — wait for the "FM injected" notification
3. Get in a vehicle with the game radio on — FM selects Custom and follows that radio state
4. Press **R1 + Down** to open the MVFG FM page

## Custom Stations

Upload `stations.txt` to `/data/gta6-fm/` via FTP (port 2121):

```
# One station per line: Name=URL
THE LYNX CLASSIC ROCK=http://rock-lynxradio.radioca.st/stream
90s90s Hits=http://streams.90s90s.de/pop/mp3-192/streams.90s90s.de/
101 SMOOTH JAZZ=http://jking.cdnstream1.com/b22139_128mp3
Bassdrive DnB=http://bassdrive.radioca.st:8702/
```

> **Note:** Only `http://` URLs work. HTTPS is not supported.

Station connections and startup buffering have time limits. GTA6-FM skips failed entries and, when the active non-Spotify source is empty or all of its entries have failed, switches to Spotify. If Spotify is not connected yet, the Spotify source waits with the FM controls available; fix the station list and use Refresh to rescan it.

Find free stations at [radio-browser.info](https://www.radio-browser.info/).

## Built-In Stations

<details>
<summary>35 stations across 16 genres</summary>

| Genre | Stations |
|-------|----------|
| 90s Hits | 90s90s Hits, Eurodance Classic |
| 80s Hits | .977 80s, 100% Radio 80, 1000 HITS 80s |
| Pop | Radio 105, FUN Radio |
| Classic Rock | Virgin Radio Classic Rock, THE LYNX CLASSIC ROCK, THE LYNX SUPER 70S |
| Hard Rock / Metal | Hard Rock Heaven, ChroniX Radio Metalcore |
| Grunge | 90s90s Grunge, Studio Brussel |
| Hip Hop / R&B | 2000 FM RnB & Hip-Hop, RDMIX LOVE SONGS |
| Electronic / Dance | Loca FM Urban, Bassdrive DnB, Nightwave Plaza |
| Lo-Fi / Ambient | Lofi 24/7, Ambient Sleeping Pill |
| Jazz | 101 SMOOTH JAZZ |
| Blues | 1.FM Blues |
| Classical | Your Classical Relax |
| Latin / Reggaeton | Los 40 Mexico, Latina Reggaeton, Chocolate FM |
| Reggae | La Grosse Radio Reggae |
| Oldies | Addictive 50s Golden Oldies, Nostalgie New York, J1 Gold Oldies, Radio Caroline |
| Country | .977 Country |
| Bollywood | Hits Of Bollywood |

</details>

## Settings

### In-Overlay Settings Tab

The overlay's Settings tab (D-Pad navigate, Cross to change):

| Setting | Options |
|---------|---------|
| **Order** | Shuffle / Sequential |
| **Theme** | Cycle through installed themes |
| **Widget** | Show / Hide the now-playing widget |
| **Refresh** | Rescan music library |
| **Covers** | Rescan cover art |
| **About** | Version info |

### Config File

Edit `/data/gta6-fm/radio.txt` (auto-created on first run):

```
shuffle=1          # 1 = shuffle / 0 = sequential
volume=35          # 0-100
```

## Remote Control

Send UDP to your PS5 on port `9112`:

```bash
echo "next" | nc -u <ps5-ip> 9112
```

| Command | Action |
|---------|--------|
| `next` / `prev` | Switch station |
| `pause` / `resume` | Pause / resume |
| `stop` | Stop player |
| `vol 50` | Set volume |
| `status` / `diag` | Get info |

## Local Music

Upload audio files via FTP to `/data/gta6-fm/` or put them on USB under a `radio/` folder. Supported: MP3, FLAC, WAV, OGG.

## How It Works

```
┌─────────────┐    inject     ┌──────────────┐    kernel     ┌──────────────┐
│  GTA6-FM    │──────────────▶│   GTA VI     │    memory     │  SceShellUI  │
│  (payload)  │  radio wheel  │  (game)      │    writes     │  (audio out) │
│             │  + code caves │              │◀─────────────│              │
│  streams &  │               │  "Custom"    │              │  audio stub  │
│  decodes    │──────────────▶│   station    │              │  48kHz mono  │
│  audio      │   UDP PCM     │   in wheel   │              │  to speakers │
│             │               │              │              │              │
│  renders    │   fm_bridge   │  MVFG reads  │              │              │
│  overlay ──▶│──────────────▶│  tile buffer │              │              │
│  (HDR)      │  shared .bss  │  + composites│              │              │
└─────────────┘               └──────────────┘              └──────────────┘
```

1. Payload loads, waits for GTA VI
2. Injects "Custom" station into the radio wheel
3. Installs code caves for silent audio + station detection
4. Launches audio service inside SceShellUI (which has speaker access)
5. Streams/decodes audio → resamples to 48 kHz → sends to ShellUI stub
6. Updates radio wheel text with current station/song name
7. Renders overlay UI into tile-ordered HDR buffer via `fm_bridge` shared memory
8. MVFG's present thread composites the overlay into every game frame

## Project Structure

```
src/
  player/              Radio player core
    radio.c            Main loop, playlist, commands, resume, notifications
    game.c             GTA VI integration (radio wheel, caves, vehicle, pad input)
    gpu_overlay.c      HDR overlay renderer (menu, track browser, widget, themes)
    cover_art.c        Cover art loader and thumbnail cache
    decoders.c         MP3/FLAC/WAV/OGG (dr_libs + stb_vorbis)
    stream.c           HTTP streaming, ICY metadata, DNS
    fm_bridge.h        MVFG shared-memory bridge struct definition
    radio_icon_png.h   Embedded radio icon (auto-generated C byte array)
  svc/                 Audio service
    radio_svc.c        Speaker service (runs inside SceShellUI)
    shellui_inject.c   ShellUI code injection + audio stub
    svc_inject.c       Service process launcher
  third_party/         dr_libs, stb_vorbis
```

## Logs

```bash
# Fetch via FTP
curl ftp://<ps5-ip>:2121/data/gta6-fm/radio.log
```

## Station Credits

All built-in stations are free-to-listen internet radio streams. Full credit to:

| Station | Broadcaster |
|---------|-------------|
| 90s90s Hits / Grunge | [90s90s](https://www.90s90s.de/) |
| .977 80s / Country | [dotFM Networks](https://www.977music.com/) |
| 100% Radio 80 | [100% Radio](https://www.100radio.ch/) |
| 1000 HITS 80s | [1000 HITS](https://www.1000hits.com/) |
| Radio 105 | [Radio 105](https://www.105.net/) |
| FUN Radio | [FUN Radio](https://www.funradio.fr/) |
| Virgin Radio Classic Rock | [Virgin Radio Italy](https://www.virginradio.it/) |
| THE LYNX Classic Rock / Super 70s | [The Lynx](https://www.thelynx.net/) |
| Hard Rock Heaven | [Hard Rock Heaven](https://www.hardrock.fm/) |
| ChroniX Radio Metalcore | [ChroniX Aggression](https://www.chronixradio.com/) |
| Studio Brussel | [VRT](https://stubru.be/) |
| 2000 FM RnB & Hip-Hop | [Big R Radio](https://www.bigrradio.com/) |
| RDMIX LOVE SONGS | [RDMIX](https://rdmix.com/) |
| Loca FM Urban | [Loca FM](https://www.locafm.com/) |
| Bassdrive DnB | [Bassdrive](https://bassdrive.com/) |
| Nightwave Plaza | [Nightwave Plaza](https://plaza.one/) |
| Lofi 24/7 | [Lofi 24/7](https://www.lofi247.com/) |
| Ambient Sleeping Pill | [Stereoscenic](https://stereoscenic.com/) |
| 101 SMOOTH JAZZ | [101 Smooth Jazz](https://101smoothjazz.com/) |
| 1.FM Blues | [1.FM](https://www.1.fm/) |
| Your Classical Relax | [MPR / APM](https://www.yourclassical.org/) |
| Los 40 Mexico | [Prisa Radio](https://los40.com.mx/) |
| Latina Reggaeton | [Latina](https://www.latina.fr/) |
| Chocolate FM | [Chocolate FM](https://www.chocolatefm.es/) |
| La Grosse Radio Reggae | [La Grosse Radio](https://www.lagrosseradio.com/) |
| Addictive 50s Golden Oldies | Addictive Radio |
| Nostalgie New York | Nostalgie |
| J1 Gold Oldies | [J1 Radio](https://www.j1radio.com/) |
| Radio Caroline | [Radio Caroline](https://www.radiocaroline.co.uk/) |
| Hits Of Bollywood | [Zeno.FM](https://zeno.fm/) |

Stations discovered via [radio-browser.info](https://www.radio-browser.info/). All streams are freely available for personal listening.

## Credits

- **MVFG** — Frame generation mod providing the HDR overlay bridge, tile-ordered compositing pipeline, shared-memory input forwarding, and double-buffered render surface. GTA6-FM's entire overlay UI is composited through MVFG's present thread
- **[VI-Patch](https://github.com/ZiZc3/VI-Patch)** by ZiZc3 — Radio wheel injection, code caves, vehicle detection, name capture, and game integration architecture. GTA6-FM's game integration is built on VI-Patch's reverse engineering of GTA VI's radio system (PPSA38500 v01.002.001)
- [dr_libs](https://github.com/mackron/dr_libs) by David Reid — MP3, FLAC, WAV decoding (public domain / MIT-0)
- [stb_vorbis, stb_image, stb_truetype](https://github.com/nothings/stb) by Sean Barrett — OGG Vorbis decoding, image loading, font rendering (public domain)
- [PS5 Payload SDK](https://github.com/john-tornblom/ps5-payload-sdk) by John Tornblom
- PS5 jailbreak & homebrew community

## License

Provided as-is for educational and personal use on jailbroken PS5 consoles.

### Third-Party Licenses

| Library | License | Author |
|---------|---------|--------|
| dr_mp3, dr_flac, dr_wav | Public domain / MIT-0 | David Reid |
| stb_vorbis, stb_image, stb_truetype | Public domain (Unlicense) | Sean Barrett |
| PS5 Payload SDK | ISC | John Tornblom |
