# Cantus

![Cantus](assets/cantus-lockup.png)

> Formerly **MusicPlayer** — renamed to **Cantus** in version `2026.09.100`
> (same player, same project; the repo lives at
> `github.com/LostInTheBugs/Cantus`).

A **MP3 / MP4 audio player for Windows 11**, written in C (Win32 API),
cross-compiled from Linux with MinGW-w64.

- Decoding: **FFmpeg** (libavformat / libavcodec / libswresample)
- Audio output: **miniaudio** (WASAPI / DirectSound / WinMM)
- Speed from 0.5× to 2× in 0.5 steps · volume 0–200 % (boost included) · stop resets to 0 s
- Drag & drop files, keyboard shortcuts
- **Play/Pause/Stop/Next buttons + volume slider** (0–100 % blue, 100–200 % orange boost) built into the window
- **Folder playback**: File ▸ Open folder… (or drag & drop a folder, or pass it on the command line) — all MP3/MP4 are played in order, subfolders included, next track starts automatically
- **CD audio playback**: File ▸ Open CD… (MCI) — tracks listed as “CD Track N”, auto-advance
- **Podcasts**: File ▸ Podcasts… — subscribe to RSS feeds (episodes streamed directly from their URL by the engine, read/unread, resume position, offline download to any folder via a save dialog); **Playlist** button loads the podcast episodes into the Playlist window without starting playback; **Search…** finds podcasts in directories (Apple Podcasts by default — add more sources: Listen Notes, Podcast Index…, or direct RSS feeds, like the plugin repositories)
- **Now playing panel (podcasts)**: title, description and **offline transcription** (Plugins ▸ Whisper models… — download official whisper.cpp models directly or add a local one, pick the default; live **progress bar + %** while transcribing, scrollable transcript below)
- **FFmpeg 9.x runtime as a base plugin**: the launcher (`Cantus.exe`) downloads the decoding DLLs automatically on first run (LGPL, replaceable — see Settings ▸ Plugin repository…, entry “FFmpeg runtime”)
- **Web server (remote control)**: Settings ▸ Web server… — open the page from your phone/tablet: control playback, see metadata (title/artist/album/year), the cover, the playlist with the current track highlighted, and pick the audio output: this computer, phone, or both (WAV stream); optional **access code**
- **DJ Mixing**: 2-deck mixer on the web page (volume, pitch ±12 %, 3-band EQ, crossfader, via Web Audio API) **and** on the computer itself (console with per-deck play/pause/stop, volumes, crossfader, pitch — deck B is a real second decoder **in the engine**, mixed into the stream and sent to every client); the mode is synchronized both ways (Settings ▸ DJ Mixing ⇄ web)
- **Session persistence** (`config.yml` in `%APPDATA%\Cantus`): volume, speed, last folder/file and web server config are saved on exit and restored on startup — playlists are rescanned (new files added, removed files dropped) and playback resumes on the current track
- **True fullscreen** (F11 or the ⛶ button): covers the monitor under the cursor; **multi-screen fullscreen** configurable in Settings ▸ Interface… — number of screens used (auto-detected) and per-screen content: visual effect, playlist, lyrics or cover
- **Playlist window** (Ctrl+L): numbered tracks, current track highlighted, double-click to play
- **Progress bar** with color gradient
- **Skins** (Plugins ▸ Skins): 11 skins — color palettes and **full-window skins** (radio, Winamp) with background image, per-skin layout (hidden menu + right-click, controls on top) and visualizer zone; choice in Settings ▸ Interface…
- **Update checker**: Settings ▸ Update… — automatic (notify), **fully automatic (apply and restart)**, manual, or disabled — with the **check interval** (at startup only, every hour, 6 hours or day), the **release notes** of every version you missed — with **updates type** (all / fixes only `-cX`) and **delay** (0, 1 day, 1 week, 1 month); the download is installed only if it matches the size and SHA-256 published by GitHub
- **Client/server architecture**: the engine (`cantus-core.exe`) is separated from the UI (`Cantus.exe`) — the engine exposes a **public REST API** (port 8080) documented in [API.md](API.md): state, playlist, cover, commands, audio stream (PCM WAV), audio levels; it also hosts the network service plugins (web server, UPnP, RTP, Multiroom) so they keep running without the interface. Default: the client launches the engine on startup and stops it on exit
- **Multilingual**: plain-text `lang/*.lang` files (English built-in, French provided, Settings ▸ Interface… — see [lang/README.md](lang/README.md))
- **Plugin architecture** (skins, audio effects, visuals, services) — API version 4:
  - **Visuals**: color spectrum, rotating 3D spectrum (rainbow), 3D isometric landscape, LED VU meter, fireworks, fractal plasma, hypnotic tunnel — all synced to the music
  - **Effects**: Volume booster (+25 %), Sound Quality (sub-bass filter, bass boost, presence, soft limiter)
  - **Services**: Web server (8000), REST API (8080), DLNA/UPnP media server (8081), RTP/AES67 multicast output (5004), Multiroom, TeamSpeak Broadcast, MP3 metadata (ID3 tags), cover art, lyrics (.lrc)
  - **Network configuration**: Settings ▸ Network… — port and listening IPs per service

## Version

`2026.09.100-c1` — see [CHANGELOG.md](CHANGELOG.md)

## Run on Windows 11

1. Copy the `bin/` folder (or unzip `dist/Cantus-2026.09.100-c1-win64.zip`)
   to the Windows machine.
2. Run `Cantus.exe`. No installation required
   (the FFmpeg DLLs are in the same folder).
   `cantus-core.exe` (the engine) is launched and stopped
   automatically by the client.

> The `plugins/` folder must sit next to `Cantus.exe`:
> it is created automatically on first launch if missing.

## Development on Linux (this repo)

Ubuntu prerequisites:

```bash
sudo apt install gcc-mingw-w64-x86-64 wine64 ffmpeg zip unzip curl
```

Vendor dependencies (not stored in the repo — see `.gitignore`):

```bash
make setup    # downloads miniaudio and a pinned FFmpeg 9.1 win64 build (BtbN),
              # and copies whisper.cpp from repo/ffmpeg/
```

Build and test:

```bash
make          # → bin/Cantus.exe (+ FFmpeg DLLs)
make test     # builds, generates test files and plays them under Wine
make zip      # portable Windows archive
```

### macOS (cross-compile to Windows)

The same Makefile works on macOS with the MinGW-w64 toolchain:

```bash
brew install mingw-w64
make          # → bin/Cantus.exe — identical output, no code change
make zip      # portable Windows archive
```

`make test` needs Wine (optional on macOS: `brew install --cask wine-stable`).

### Native Linux / macOS build

The UI is pure **Win32**, so the player itself only targets Windows.
The audio engine (FFmpeg + miniaudio) is portable, but no native
frontend is provided — building the engine natively on Linux/macOS
would require pairing it with a native UI (not included).

## Client/server architecture

Since 2026.08.039 the player is split in two executables:

| | `cantus-core.exe` (engine) | `Cantus.exe` (client) |
|---|---|---|
| Role | Playlist, FFmpeg decoding, CD, **network service plugins** (web server 8000, REST 8080, UPnP 8081, RTP/AES67, Multiroom) | Window, menus, skins, visuals, equalizer, **local audio output** (miniaudio), TeamSpeak Broadcast |
| Audio | Decodes and **streams the PCM**; the position advances at the pace of the clients reading `/stream` | Receives `/stream` and plays it on the local sound card |
| Lifecycle | Default: launched/stopped by the client | Always launched by the user |

The engine exposes a **public REST API** — standard HTTP/JSON, usable
from any language:

- `GET /api/state` — full state (position, duration, track, metadata…)
- `GET /api/plist`, `GET /api/cover`, `GET /api/levels`
- `GET /stream` — audio PCM WAV 44,1 kHz stereo 16-bit
- `POST /api/cmd` — play, pause, stop, next, prev, seek, speed,
  shuffle, open, playidx, shutdown (JSON, anti-CSRF)

Full documentation (payloads, examples in Python/curl): **[API.md](API.md)**.

## Usage

| Action | Menu | Shortcut |
|---|---|---|
| Open MP3/MP4 | File ▸ Open… | Ctrl+O (or drag & drop) |
| Open folder (playlist) | File ▸ Open folder… | drag & drop a folder |
| Play / Pause | File ▸ Play/Pause or window button | Space |
| Stop (reset to 0 s) | File ▸ Stop or window button | S |
| Next track | File ▸ Next or window button ⏭ | N |
| Previous track | File ▸ Previous or window button ⏮ | — |
| Shuffle | File ▸ Shuffle (checked) or window button 🔀 | — |
| Speed 0.5× / 1× / 1.5× / 2× | Settings ▸ Speed | — |
| Volume | window slider | ↑ / ↓ |
| Fullscreen | Settings ▸ Fullscreen | F11 (or ⛶ / Esc) |
| Check for updates | Settings ▸ Check for updates… | — |

## Plugins

Plugins are DLLs loaded from `plugins/` (next to the exe).
Four types are defined by the API v4:

- **Skin** (`MP_PLUGIN_SKIN`) — customizes the window
- **Audio effect** (`MP_PLUGIN_AUDIO_EFFECT`) — real-time PCM processing
- **Visual** (`MP_PLUGIN_VISUAL`) — rendering in the display area
- **Service** (`MP_PLUGIN_SERVICE`) — web server, metadata, network outputs…

See [plugins/README.md](plugins/README.md) and `src/plugin.h` for the API.
Menu **Plugins ▸ Reload** to load/unload without restarting.

## Project layout

```
Cantus/
├── Makefile               # cross-build Linux → Windows
├── src/
│   ├── main.c             # client: Win32 UI (menus, buttons, slider, D&D, i18n)
│   ├── core/              # engine: core_main.c (headless), core_http.c (REST API), core_playlist.c
│   ├── player.c/.h        # engine: FFmpeg + miniaudio + ring buffer (two builds: client / core)
│   ├── plugin.h           # plugin API (v3)
│   ├── plugin_loader.c/.h # plugin scan/loading
│   ├── lang.c/.h          # i18n engine (lang/*.lang)
│   └── update.c/.h        # update checker (GitHub releases, WinINet)
├── API.md                 # public engine API (client/server)
├── lang/                  # language files (en, fr)
├── plugins/               # plugins to drop in (see README)
├── examples/              # plugin sources (built by make plugins-examples)
├── vendor/                # miniaudio.h + FFmpeg win64 (BtbN)
├── bin/                   # exe + DLLs (what goes to Windows)
│   ├── core_plugins/      # engine-only service plugins (webserver, upnp, rtp, multiroom…)
│   └── plugins/           # client plugins (skins, visuals, effects, services)
├── test/                  # generated test files
└── dist/                  # portable archives
```

## Development cost (LLM)

This project was built entirely through AI-assisted sessions (Hermes Agent). Usage so far:

| Metric | deepseek-v4-flash | deepseek-v4-pro | **Total** |
|---|---|---|---|
| Input tokens | 9 858 278 | 344 314 | **10 202 592** |
| Output tokens | 5 104 439 | 110 536 | **5 214 975** |
| **Subtotal (input + output)** | **14 962 717** | **454 850** | **15 417 567** |
| Cache read (reused at reduced price) | 1 389 711 616 | 31 611 264 | **1 421 322 880** |
| API calls | 4 941 | 229 | **5 170** |
| **Estimated cost** | **≈ 6.32 USD** | **≈ 0.36 USD** | **≈ 6.68 USD** |

Full breakdown: [TOKENS.md](TOKENS.md).

## License

MIT — see [LICENSE](LICENSE).

**FFmpeg** (décodage audio) is linked dynamically and distributed as
separate binaries built from the **BtbN `win64-lgpl-shared`** builds
(FFmpeg 9.x, **LGPLv2.1+** — see `LICENSE-FFmpeg.txt` shipped in the
archive). The project's own source code stays under MIT; FFmpeg's
obligations (LGPL notice, source availability) are carried by the
bundled FFmpeg binaries.
