# ESP32-P4 SB Player

An FSEQ sequence player for the ESP32-P4 that drives holiday and animated light displays. Reads `.fseq` v2 files from an SD card and streams channel data out over E1.31 (sACN) and/or DDP to LED controllers, with synchronized audio playback and a time-based scheduler.

## Downloads

Rolling builds of `main`, updated automatically by GitHub Actions on every push:

- **Firmware** - [firmware-latest](https://github.com/computergeek1507/sb_player_esp/releases/tag/firmware-latest): `SBPlayer.ino.bin` (update), `littlefs.bin` (web pages), `SBPlayer.ino.merged.bin` (first flash over USB)
- **SB Card Builder** - [builder-latest](https://github.com/computergeek1507/sb_player_esp/releases/tag/builder-latest): Flutter and Qt Windows apps, and the Python script; the web version is at <https://computergeek1507.github.io/sb_player_esp/>

## Features

- **FSEQ v2 playback** — reads uncompressed sequences from SD card, frame-accurate timing via FreeRTOS tasks
- **E1.31 (sACN) output** — up to 8 outputs, unicast or multicast, configurable universe/channel mapping
- **DDP output** — up to 8 outputs with per-output channel mapping; standard DDP v1 header (offset in bytes 4-7, length in 8-9), offsets counted from the start of the sequence ("keep channel numbers")
- **Audio playback** — WAV and MP3 via I2S DAC (PCM5102A / UDA1334A), auto-matched from sequence media field
- **MultiSync** — FPP MultiSync master (sequence sync on UDP 32320, broadcast or unicast to up to 16 **Remote IPs** set on the Config page): FPP players in Remote mode, and SB Pixel 16 boards set to FPP Remote, play their own copy of the sequence in step
- **Scheduler** — time-windowed autoplay with named playlists; repeat and shuffle support
- **Trigger inputs** — two GPIOs that play a sequence, start a playlist, or tell an FPP to run a Command Preset slot, the same way SBPixel16's trigger inputs do
- **Wired Ethernet** — DHCP or static IP; NTP time sync
- **Time zone with daylight saving** — pick a zone on the Config page (US zones, UK, Central Europe, Australia Eastern, UTC, a fixed offset, or any POSIX TZ string, saved as `tz` in `config.json`). Schedules and the OLED clock follow it, with or without network time. Configs from before this setting keep their fixed `tz_offset_mins`. **Set from this computer** on the Config page sets the clock (and the RTC) for networks with no time server
- **WiFi AP** — always-on access point for configuration (`SB-Player` / `sbplayer` by default)
- **Web UI** — browser-based management for config, outputs, sequences, playlists, schedule, the SD card (file details, delete, FAT32 format), and OTA firmware updates
- **OLED status display** — 128×64 SSD1306 shows IP, current sequence, frame progress, FPS, and audio state
- **RTC support** — DS3231, DS1307, or PCF8523 for accurate scheduling without NTP; NTP writes back to RTC on first sync

## Repository Layout

```
firmware/SBPlayer/       Arduino sketch and headers
  SBPlayer.ino           Main sketch: setup, playback task, audio task, loop
  config.h               Device config struct + JSON load/save
  fseq.h                 FSEQ v2 parser
  audio.h                I2S audio player (WAV/MP3)
  e131.h                 E1.31/sACN sender
  ddp.h                  DDP sender
  multisync.h            FPP MultiSync master
  scheduler.h            Time-based scheduler + playlist engine
  oled.h                 SSD1306 OLED driver
  rtc.h                  RTC abstraction (DS3231/DS1307/PCF8523)
  sdupdate.h             Firmware / web pages update from the SD card at boot
  triggers.h             GPIO trigger inputs + FPP Command Preset POST
  webui.h                Async HTTP + WebSocket API and web UI
  data/                  LittleFS web pages (config, outputs, sequences,
                          playlists, schedule, SD card, inputs, OTA)

hardware/                KiCad ( PCB project (ESP32-P4 + OLED, I2S audio and RTC carrier)
  ESP32-P4_OLED.*        Schematic, PCB, project files
  jlcpcb/                JLCPCB-ready gerbers, BOM, and CPL

tools/                   SB Card Builder (prepares the SD card from xLights)
  sb_card_builder.py     Python / Tkinter version (GUI + command line)
  sb_card_builder_flutter/  Flutter version (Windows desktop and web)
  sb_card_builder_qt/    C++ / Qt 6 version (GUI + command line)
  icon/                  App icon and the script that generates it
```

## Hardware

The carrier board breaks out:

| Connector | Purpose |
|-----------|---------|
| J1 (2×13) | ESP32-P4 module |
| J2 (1×4)  | I2C OLED (SSD1306) |
| J3 (1×6)  | I2S DAC (UDA1334A pin-compatible) |
| J4 (1×6)  | I2S DAC (PCM5102A pin-compatible) |
| U3        | PCF8523T RTC with 32.768 kHz crystal |
| U2        | CR1220 RTC battery backup |

Production files for JLCPCB are in `hardware/jlcpcb/`.

## Firmware Setup

**Board**: `esp32:esp32:esp32p4`, Partition Scheme **Minimal SPIFFS** (`PartitionScheme=min_spiffs`), Arduino ESP32 core 3.x. The firmware no longer fits the default scheme's 1.25 MB app slots; `firmware/SBPlayer/partitions.csv` holds the same layout (two 1.9 MB app slots, 128 KB LittleFS).

**Required libraries** (install via Arduino Library Manager or clone into `~/Arduino/libraries`):
- ESP Async WebServer (ESP32Async) and Async TCP
- ArduinoJson
- ESP8266Audio (provides `AudioFileSourceSD`, `AudioGeneratorWAV/MP3`, `AudioOutputI2S`; supports ESP32)
- Adafruit GFX Library
- Adafruit SSD1306
- RTClib

The GitHub Actions workflow `.github/workflows/firmware.yml` builds the firmware with arduino-cli (ESP32 core 3.3.8, Minimal SPIFFS partition scheme) and a `littlefs.bin` of the web pages; both are attached to each run as the `SBPlayer-firmware` download.

**Build and flash**:
1. Open `firmware/SBPlayer/SBPlayer.ino` in Arduino IDE
2. Select board `ESP32P4 Dev Module`, **Tools → Partition Scheme → Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)**, and your port
3. Flash the sketch
4. Flash the LittleFS filesystem image (`littlefs.bin`) using the ESP32 LittleFS upload tool — this deploys the web UI pages

**Boards flashed before the partition change** need one full USB flash of `SBPlayer.ino.merged.bin` (then `littlefs.bin`): the partition table can't be changed by an OTA or SD-card update, and a new `firmware.bin` won't fit the old 1.25 MB slot (the update fails and the old firmware keeps running). The LittleFS area moves, so settings saved on the device (`config.json`, outputs) are reset — re-enter them, or put `outputs.json` on the card to import it again.

## SD Card Layout

```
/sequences/      FSEQ v2 sequence files + matching audio (*.wav / *.mp3)
/playlists/      JSON playlist files
schedule.json    Active schedule (created/managed via web UI)
firmware.bin     Optional firmware update (SBPlayer.ino.bin), installed at boot
littlefs.bin     Optional web pages update (LittleFS image), installed at boot
update.log       Result of each update the player installed from the card
```

The card must be **FAT32** (or FAT16): exFAT, which most cards over 32 GB ship with, is not supported. The **SD Card** page (`/sd.html`) says when a card isn't FAT32 and can format it.

**Updating from the SD card** — at boot the player flashes `/littlefs.bin` and then `/firmware.bin` if they are on the card, renames each to `*.installed.bin` (or `*.failed.bin`, so a bad file is only tried once), appends the result to `/update.log` and restarts. `config.json` and `outputs.json` are kept across a web pages update. Use `SBPlayer.ino.bin`, not `SBPlayer.ino.merged.bin` (the merged image is for a full USB flash). The SB Card Builder's *Player update* tab, or `--firmware` / `--littlefs` on the command line, checks the files and copies them to the card. Updates can also be uploaded over the network from `/ota.html`.

Example `schedule.json`:
```json
{
  "entries": [
    { "days": 127, "start_hour": 18, "start_min": 0,
      "end_hour": 23, "end_min": 0, "playlist": "default.json" }
  ]
}
```

An entry whose end is before its start runs past midnight and belongs to the day it starts on (18:00 to 01:00 on Friday covers 00:30 Saturday); start = end plays all day. `boot_playlist` starts at power-on without waiting for the clock and, by default, also plays between entries. With `"boot_until_clock": true` it only plays until the clock is set, then the schedule alone decides (dark between entries). SB Show Builder writes this form when its schedule is on.

Example `playlists/default.json`:
```json
{ "repeat": true, "shuffle": false, "entries": ["show1.fseq", "show2.fseq"] }
```

## Trigger Inputs

Two GPIOs (`trigPin[0]`/`trigPin[1]`, `-1` = not wired — wire a button, PIR or relay contact between the pin
and GND, active LOW with the internal pull-up) each fire a configured action when the contact closes
(debounced, once per press), set on the **Inputs** page or in `config.json`'s `triggers` array:

- **play a sequence** from the SD card (`action` 1, `file`): plays over whatever is showing, exactly like
  `POST /api/play` — nothing extra needed for the interrupted show to carry on once it ends.
- **start a playlist** (`action` 2, `playlist`): takes over like a schedule window would — once through, or
  looping per the playlist's own `"repeat"` — and hands back to an active schedule window within about 10
  seconds once it ends; it does not resume a boot playlist on its own.
- **run an FPP preset slot** (`action` 3, `slot` 1-255): `POST http://<fpp_host>/api/command` with FPP's
  *Trigger Command Preset Slot* command.

Firing an input again while its action is still running starts it over. A changed GPIO pin needs a reboot.

```json
{ "fpp_host": "192.168.1.50",
  "triggers": [ { "pin": 4, "action": 1, "file": "door.fseq", "playlist": "", "slot": 1 },
                { "pin": 5, "action": 2, "file": "", "playlist": "halloween.json", "slot": 1 } ] }
```

`/api/status` reports `trigger`, the last event, e.g. "Input 1: playing door.fseq". `POST /api/trigger?input=1|2`
fires an input as if it closed (the **Inputs** page's Test button).

## SB Card Builder

`tools/sb_card_builder.py` prepares the SD card from an xLights show folder (Python 3.9+, Tkinter):

```
python tools/sb_card_builder.py                                   # GUI
python tools/sb_card_builder.py --show <show folder> --out <SD>   # command line
```

- **Outputs** — reads `xlights_networks.xml` and writes `outputs.json` (E1.31 and DDP controllers). The player imports this file from the card on the next boot and renames it to `outputs.imported.json`.
- **Sequences** — converts xLights `.fseq` files (zstd / zlib compressed, sparse, v1 or v2) to the uncompressed FSEQ v2 the player reads, and copies the matching `.mp3` / `.wav` into `/sequences`.
- **Playlists / Schedule** — builds `playlists/*.json` and `schedule.json`.
- **Player update** — copies a firmware image (`SBPlayer.ino.bin`) and/or web pages image (`littlefs.bin`) to the card root, after checking that each is the right kind of image for the ESP32-P4; the player installs them at its next boot. Command line: `--firmware <bin>` and `--littlefs <bin>` with `--out`.
- **SB Pixel 16 export** — writes sequences for an [SB Pixel 16](https://github.com/computergeek1507/sb_pixel_16) controller instead: pick it under *Export for* on the Sequences tab, or use `--pixel16 <controller name>` with `--show` and `--out`. Each file holds only that controller's channels, uncompressed, in `/sequences`; no audio, `outputs.json`, playlists or schedule are written, because that controller just loops the folder. For an E1.31 controller (or DDP without *Keep Channel Numbers*) the channels are renumbered from 1, matching the port start channels used for E1.31. For DDP with *Keep Channel Numbers* they keep their xLights numbers (stored as one sparse range). The controller buffers at most 262,144 channels per frame and plays the first 64 files.

zstd-compressed sequences (the xLights default) need `python -m pip install zstandard` on Python older than 3.14.

The same tool also exists in two other forms. All three write identical files.

**Flutter (Windows desktop and web)** — `tools/sb_card_builder_flutter`, needs the Flutter SDK:

```
cd tools/sb_card_builder_flutter
flutter run -d windows            # or: flutter build windows  -> build\windows\x64\runner\Release\
flutter run -d chrome             # or: flutter build web      -> build\web\
```

The web build reads and writes folders through the File System Access API, so it needs Chrome or Edge on a computer, served from `localhost` or https. The Flutter app uses the same dark color scheme as the player's web UI.

The web version is deployed to GitHub Pages by `.github/workflows/sb_card_builder_flutter.yml` on every push to `main` that changes the Flutter app: <https://computergeek1507.github.io/sb_player_esp/>.

To host the web build on your own web server instead:

```
flutter build web --release --base-href /sbcard/   # path it will be served from; omit for the site root
```

Copy everything in `build\web\` to that path on the server. The server must use https, and should serve `.wasm` as `application/wasm`. Send `index.html`, `flutter_bootstrap.js` and `flutter_service_worker.js` with `Cache-Control: no-cache` so visitors get new versions after an upload.

**C++ (Qt 6 Widgets)** — `tools/sb_card_builder_qt`, needs Qt 6, CMake 3.21+ and a C++17 compiler; zstd, nlohmann/json and pugixml are downloaded during configure:

```
cd tools/sb_card_builder_qt
cmake -S . -B build -DCMAKE_PREFIX_PATH=<Qt kit, e.g. D:/Qt/6.8.3/msvc2022_64>
cmake --build build --config Release
build\Release\sb_card_builder.exe                               # GUI
build\Release\sb_card_cli.exe --show <show folder> --out <SD>   # command line
```

## Discovery

The player names itself `sb-player-A1B2` from the last two bytes of its MAC while **Hostname** is left at the default `sb-player` (a custom hostname is used as is). The name's `A1B2` suffix is shown after the IP on the OLED. SB Show Builder's **Discover** button finds it:

- **UDP**: send the 10 bytes `SBDISCOVER` to port **48950** (broadcast is fine), on Ethernet or the Wi-Fi AP. The player answers the sender with one JSON datagram: `{"sb":1,"type":"sbplayer","name":"sb-player-A1B2","mac":"…","version":"1.0.0","build":2,"port":80}`. Its IP is the reply's source address.
- **mDNS**: `http://sb-player-a1b2.local/`, services `_http._tcp` and `_sbshow._tcp` (TXT: `type`, `mac`, `version`, `build`).

`firmware/SBPlayer/sb_discovery.h` is shared with the SB Pixel 16 firmware (keep the copies the same). `/api/status` also reports `name`, `mac`, `version` and `build`.

## Default Pin Assignments

| Function | GPIO |
|----------|------|
| I2S BCLK | 26 |
| I2S LRCLK | 25 |
| I2S DATA | 22 |
| OLED SDA / RTC SDA | 7 |
| OLED SCL / RTC SCL | 8 |
| Ethernet PHY addr | 1 |
| Ethernet MDC | 31 |
| Ethernet MDIO | 52 |
| Ethernet power | 51 |

All pins are configurable via the web UI.

## Web UI Endpoints

| Path | Description |
|------|-------------|
| `/` | Dashboard — playback status, play/stop |
| `/config.html` | Device settings (network, audio, RTC, hostname) |
| `/outputs.html` | E1.31 and DDP output configuration |
| `/sequences.html` | Browse and play sequences from SD |
| `/playlists.html` | Manage playlists |
| `/schedule.html` | Time-based schedule editor |
| `/sd.html` | SD card: space, every file with sequence details (length, frames, FPS, channels, audio, why a sequence won't play), delete, FAT32 format |
| `/inputs.html` | Trigger input configuration |
| `/test.html` | Test patterns sent straight to the configured outputs, no sequence needed |
| `/ota.html` | OTA firmware update |
| `/api/status` | JSON playback status (also pushed via WebSocket `/ws`) |
| `/api/trigger?input=1\|2` | `POST` — fire a trigger input as if it closed |
| `/api/files?path=...` | POST one file (multipart) to the SD card: `/sequences/*.fseq` `.wav` `.mp3`, `/playlists/*.json`, `/schedule.json`, `/outputs.json`. Written to `<path>.part` and swapped in when complete; POST `/api/reboot` afterwards. Used by SB Show Builder's *Upload to devices* |
| `/api/sd/files` | GET card state (`ok` / `no card` / `unformatted`), space, and the files in the root and each folder one level down, with FSEQ details |
| `/api/sd/delete?path=...` | POST: delete one file (root or one folder down). If it's the playing sequence or its audio, playback stops first and the playlist moves on |
| `/api/sd/format?confirm=yes` | POST: erase the card and format it FAT32 (32 KB clusters). Runs in the background; `/api/status` → `sd_format`: `running` → `ok` / `failed` |
| `/api/system/status`, `/api/system/info` | GET — minimal FPP-compatible status/info JSON, so xLights' **FPP Connect** (add this board as an "FPP" controller by IP) recognizes it |
| `/fpp?filename=name.fseq` | POST — raw body (not multipart) upload to `/sequences/`, what FPP Connect's upload actually sends. Same `.part`-and-swap safety as `/api/files` |
| `/api/test` | `POST {"mode":0-5,"channels":N,"output":-1\|i}` — fill a channel buffer and send it to every enabled output: 0 off, 1-4 solid red/green/blue/white, 5 rainbow. `output` (default -1 = all) narrows it to one configured output (E1.31 outputs first, then DDP, in `/api/outputs`' order). Overrides playback until mode is 0. Also the **Test** page |

## License

[CC BY-NC 4.0](LICENSE) — free for personal and non-commercial use; commercial use is not permitted.

## First Boot

1. Connect to the `SB-Player` WiFi AP (password `sbplayer`)
2. Open `http://192.168.4.1` in a browser
3. Configure Ethernet, NTP timezone, output universes, and I2S pins
4. Copy sequences to the SD card and create a playlist
5. Add a schedule entry or play sequences manually from the UI
