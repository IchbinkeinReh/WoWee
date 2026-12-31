# WoWee WotlK - A fully reimplemented World of Warcraft Wrath of the Lich King client with modern rendering features

<p align="center">
  <img src="assets/Wowee.png" alt="WoWee logo" width="240" />
</p>

<em>This fork of <a href="https://github.com/Kelsidavis/WoWee">Wowee</a> is focused on the Wrath of the Lich King expansion. Every other expansion is for now fully untested and may not work or work very poor!</em>

<p>On top of the Wowee client is added:</p>
<ul>
<li>Everything in game that glows or lights up now illuminates its environment and casts shadows</li>
<li>Realistic lights and shadows via raytracing</li>
<li>Volumetric lights</li>
<li>Raytraced and interactive water</li>
<li>Normal mapping</li>
<li>iOS client</li>
<li>Windows OpenVR client</li>
</ul>
<p>All of the features above give the game a much more satisfying look and feel (even with the untouched original client data).</p>

<p>You can download the client here: <a href="https://github.com/IchbinkeinReh/WoWee/releases/latest">latest release</a>. This link is for all platforms: Windows, Linux, macOS, Android and iOS. If the latest release has no file for yours (macOS and iOS are not in every one), take it from <a href="https://github.com/IchbinkeinReh/WoWee/releases">an earlier or pre-release build</a>.</p>
<p><strong>Windows:</strong> the easiest way is to download <a href="https://github.com/IchbinkeinReh/WoWee/releases/latest/download/wowee.exe"><code>wowee.exe</code></a>, copy it directly into your WoW 3.3.5a folder (next to <code>Wow.exe</code>) and start it from there. Nothing else needs to be installed.</p>

<p align="center">
  <img src="assets/volumetric-light.png" alt="WoWee volumetric light rendering" width="100%" />
</p>

<p align="center">
  <img src="assets/realistic-lighting.png" alt="WoWee realistic light rendering" width="100%" />
</p>

<p align="center">
  <img src="assets/water.png" alt="WoWee water rendering" width="100%" />
</p>

<p align="center">
  <img src="assets/everything-lighting.png" alt="WoWee everything that glows or lights up emits light and throws shadows" width="100%" />
</p>

> [!IMPORTANT]
> WoWee is an educational and research project. It contains no Blizzard
> Entertainment assets, data, or proprietary code. You must supply your own
> legally obtained game data and comply with the laws in your jurisdiction.
> WoWee is not affiliated with or endorsed by Blizzard Entertainment.

## Beyond the 3.3.5a client

WoWee aims to look and behave like the 3.3.5a client. Everything it
adds on top is optional; most of it is off by default, so the default picture
is the original one.

**Graphics**

- **Ray traced lighting**: sun and moon shadows,
  ambient occlusion and bounced light (global illumination through light
  probes), traced against the whole world. Torches, lamps, fires, spell
  effects and glowing surfaces become real point lights with their own
  shadows, and sunlight falls through doors and windows into rooms. It uses
  the GPU's ray tracing hardware where present and a compute fallback
  elsewhere.
- **Ray traced water**: waves, reflections of the world and sky, and the bed
  seen through the water, darker and bluer with depth.
- **Interactive water**: bow waves and spreading wakes behind swimmers,
  waders and boats, waves from a swimmer's strokes, and rain rings on the
  surface.
- **Eye adaptation**: the picture brightens slowly in dark places and settles
  again in daylight.
- **Volumetric light shafts and mist**: sunbeams through trees and buildings,
  torches and lava glowing in the haze. Screen-space sun shafts and a lens
  flare are available too.
- **Normal mapping** on buildings.
- **Upscaling and anti-aliasing**: AMD FSR 3.1 and Intel XeSS, optional
  FSR 3 frame generation, FXAA, MSAA up to 8x and 16x anisotropic filtering.
- **Beyond the original's limits**: longer view distance, denser ground
  clutter, sharp stars, a modern Vulkan 1.3 renderer at any resolution, and
  optional GPU texture compression to save memory.
- **Upgraded assets**: models and textures can be taken from a later WoW
  client you own, such as Cataclysm's re-made trees
  ([upgraded assets](docs/upgraded-assets.md)).
- **Smoother flight and swimming**: flying and swimming creatures keep their
  flight or swim animation running through the short pauses between the
  pieces of path the server sends them, where the 3.3.5a client drops to the
  idle pose for a moment and starts the cycle anew. A real stop still goes to
  the idle pose, a quarter of a second later.

**Virtual reality**

- **`wowee_vr`**: the whole client in a headset through OpenXR (Meta Quest
  Link, SteamVR). The world is rendered in stereo, the interface appears as a
  panel or a large screen, and the controllers aim with a pointer. It is built
  by default on Windows x64.

**Game data**

- **Reads the original MPQs directly**: point WoWee at a 3.3.5a install and
  it reads `Data\*.MPQ` in place, in the client's patch order. There
  is no extraction step.
- **Drop-in mode**: copy `wowee.exe` into an existing WoW 3.3.5a folder and
  start it. Everything WoWee writes goes into its own `WoWee\` folder; the
  original files, `WTF\` and `Interface\` stay untouched. Every release offers
  `wowee.exe` and `wowee_vr.exe` as single downloads for this: each is one
  self-contained file that needs no DLLs beside it.
- **Streaming game data**: instead of a local install, the client can read the
  MPQs from a server ([tools/data_stream_server](tools/data_stream_server)).
  It only downloads the 256 KiB chunks the game actually reads, checks each
  one by SHA-256, and keeps them in a local cache, so a second start downloads
  almost nothing. Access needs a key. Progress is shown on the loading
  screens, and the cache can be limited in size or cleared from the settings.
- **Several expansions in one client**: Vanilla 1.12, TBC 2.4.3 and WotLK
  3.3.5a, each with its own data set, chosen per server.

**Platforms and input**

- **Android (arm64) and iOS** builds with touch controls. A start screen asks
  for a data folder, a zip to unpack or a streaming server. Linux, macOS and
  Windows run on both x86-64 and ARM64.
- **Game controllers**, with Xbox, PlayStation, Nintendo and Steam Deck button
  names.

**Interface extras**

- Optional animated portraits, a colourblind mode, an equipment manager and
  more, all under Interface → WoWee. Blizzard's own FrameXML interface and
  your addons still load as usual.
- A built-in update check against this repository's releases.

## What works

- Vulkan 1.3 terrain, WMO, M2, water/lava, particles, lighting, shadows,
  weather, and asynchronous world streaming
- SRP6 authentication, RC4 header encryption, and protocol handling for all
  three supported expansions
- Character creation and selection, movement, transports, combat, spells,
  talents, inventory, banks, vendors, trainers, quests, loot, mail, auction
  house, gossip, chat, parties, pets, maps, and taxi travel
- Blizzard's own FrameXML interface, loaded from your game data and drawn by
  the client; addons in the game's `Interface\AddOns` folder load too
- Game data read straight from the original MPQs, from a local install, in
  drop-in mode or streamed from a server; an extraction made by the asset
  builder (inside the client or the standalone `wowee_assets` window) works too
- Keyboard and mouse, or a game controller with Xbox, PlayStation, Nintendo
  and Steam Deck button names
- Zone and city music, tavern and weather ambience, footsteps, mounts, combat,
  spell and NPC voice audio
- Optional Warden module execution through Unicorn Engine x86 emulation
- Linux, macOS and Windows on x86-64 and ARM64, and **Android on arm64** with
  on-screen controls

### Experimental components

The world editor and AMD FSR 3 frame generation are early developer features.
Their interfaces, formats, runtime requirements, and behavior may change. Frame
generation is built in on Windows (its swap chain is Windows' own) and off by
default. FSR 3.1 upscaling is built in, but
graphics acceleration features are still under active development and should
not be treated as release-critical functionality.

## Quick start

### 1. Install dependencies

The desktop build uses SDL3 and needs a Vulkan 1.3 driver (MoltenVK on
macOS). Unicorn enables Warden execution. StormLib is needed by
`asset_extract`, the `wowee_assets` window and the asset builder inside the
client; without it the client still builds, with those left out.

<details>
<summary>Ubuntu / Debian</summary>

```bash
sudo apt install build-essential cmake pkg-config git \
  libsdl3-dev libglm-dev libssl-dev zlib1g-dev libx11-dev \
  libvulkan-dev vulkan-tools glslc \
  libavformat-dev libavcodec-dev libswscale-dev libavutil-dev

# Optional: Warden execution and MPQ extraction
sudo apt install libunicorn-dev
sudo apt install libstorm-dev
```

`libsdl3-dev` is in Ubuntu 25.04 and Debian 13 onward. On Ubuntu 24.04, build
SDL3 from source and install it, as CI does with `release-3.2.24`.

</details>

<details>
<summary>Fedora / Nobara</summary>

```bash
sudo dnf install gcc-c++ cmake pkgconf-pkg-config git \
  SDL3-devel glm-devel openssl-devel zlib-devel libX11-devel \
  vulkan-devel vulkan-tools glslc ffmpeg-devel

# Optional: Warden execution
sudo dnf install unicorn-devel
```

StormLib is not in the Fedora or Nobara repositories, so the asset tools need
it built from source. Install it under `/usr` so both CMake and the loader find
it without extra paths:

```bash
sudo dnf install cmake gcc-c++ zlib-devel git
git clone https://github.com/ladislav-zezula/StormLib.git
cd StormLib && mkdir build && cd build
cmake .. -DBUILD_SHARED_LIBS=ON -DCMAKE_INSTALL_PREFIX=/usr
make -j"$(nproc)"
sudo make install
sudo ldconfig
```

If you configured WoWee before installing StormLib, re-run CMake (or
`./build.sh`) so it picks StormLib up; until then `asset_extract` and the
client's asset builder are left out.

</details>

<details>
<summary>Arch Linux</summary>

```bash
sudo pacman -S base-devel cmake pkgconf git \
  sdl3 glm openssl zlib libx11 \
  vulkan-headers vulkan-icd-loader vulkan-tools shaderc \
  ffmpeg
```

Install `unicorn` for optional Warden execution. StormLib is not in the official
repositories; install `stormlib-git` from the AUR if you need the asset tools.

</details>

<details>
<summary>macOS</summary>

Vulkan runs through MoltenVK.

```bash
brew install cmake pkg-config sdl3 glm openssl@3 zlib ffmpeg \
  vulkan-loader vulkan-headers molten-vk shaderc

# Optional: Warden execution and MPQ extraction
brew install unicorn stormlib
```

</details>

For Windows/MSYS2, Visual Studio, and platform-specific notes, see the
[complete build guide](BUILD_INSTRUCTIONS.md).

### 2. Clone and build

```bash
git clone --recurse-submodules https://github.com/IchbinkeinReh/WoWee.git
cd WoWee

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

The `build.sh` and `build.ps1` helpers run the same build. AMD's FSR 3.1
upscaling and FSR 3 frame generation are in-tree (`third_party/fsr3`) and need
no external SDK.

### 3. Game data

WoWee reads a legally obtained 3.3.5a client's data in one of three ways:

- **The original MPQs, in place (recommended).** Set `WOW_DATA_PATH` to the WoW
  folder, or to its `Data` folder, or choose that folder in the client. You can
  also copy `wowee.exe` into the WoW folder and start it there (drop-in mode).
  In drop-in mode WoWee keeps everything it writes in a `WoWee\` subfolder.
  For XeSS upscaling there, unpack the release's `wowee-dropin-xess.zip`
  beside `wowee.exe`; everything else works without it.
  `WOWEE_DROPIN=0` turns drop-in mode off and `=1` forces it. On its first
  start the login screen takes the server from the installed client's
  `realmlist.wtf` and the remembered account name from `WTF\Config.wtf`
  (read only; once WoWee has saved a login of its own, that comes first).
- **Streamed from a server.** Run
  [tools/data_stream_server](tools/data_stream_server) next to a WoW folder. In
  the client, enter the server's URL and access key: on the Android/iOS data
  screen, or through `WOWEE_STREAM_URL` and `WOWEE_STREAM_KEY_FILE`. Only the
  chunks the game reads are downloaded, and they are cached locally.
- **An extraction**, described below. This is a loose-file tree with a
  generated `manifest.json`. The MPQ reader covers 3.3.5a installs, so an
  extraction is needed for Vanilla, TBC and Turtle data,
  and for [upgraded assets](docs/upgraded-assets.md).

The asset builder makes an extraction. When the client starts and finds nothing
extracted and no MPQs, it opens the builder instead of the login screen; later it is under
**more options** → **add or rebuild assets...** on the login screen, and it is
also the standalone `wowee_assets` window. Point it at your World of Warcraft
folder and it extracts into the per-user data directory the client reads.
Reopen the client when a build finishes. See [the asset manager](docs/asset-manager.md)
for upgrades, packs, and several games in one folder.

From a terminal, the scripts extract into `Data/` in the checkout:

```bash
# Linux / macOS
./extract_assets.sh /path/to/WoW/Data wotlk

# Windows PowerShell
.\extract_assets.ps1 "C:\Games\WoW-3.3.5a\Data" wotlk
```

Valid targets are `classic`, `turtle`, `tbc`, and `wotlk`. Each target is kept
separately, so multiple expansions can coexist:

```text
Data/
└── expansions/
    ├── classic/manifest.json
    ├── turtle/manifest.json
    ├── tbc/manifest.json
    └── wotlk/manifest.json
```

The login-screen **Assets** selector appears once more than one set is
installed. It normally follows the selected server's expansion and can be
overridden per saved server profile.

The client looks for data in this order:

1. `WOW_DATA_PATH`, if set
2. The folder chosen at the login screen (**more options** → **Game data** →
   **choose folder...**), or on the first-run screen with **Use an existing
   folder...**. It is saved in `data_folder.txt` in the config folder and used
   from the next start; a folder that is missing, such as an unplugged drive,
   is skipped
3. The per-user data directory, if it holds an extraction:
   `~/Library/Application Support/Wowee/Data` on macOS,
   `%LOCALAPPDATA%\Wowee\Data` on Windows, and `$XDG_DATA_HOME/wowee/Data`
   (default `~/.local/share/wowee/Data`) on Linux
4. `Data/` in the working directory, which on Linux and macOS is the
   executable's own directory. CMake links `build/bin/Data` to the checkout's
   `Data/` on Linux and macOS; on Windows `build.ps1` makes a junction

To store data elsewhere, choose the folder in the client, or:

```bash
export WOW_DATA_PATH=/path/to/extracted/Data
```

### 4. Run

```bash
./build/bin/wowee
```

Choose a server from the login screen's **Server** list, which carries
ChromieCraft and every server you have logged into. **Somewhere else...** opens
the address and port fields under **more options**, where the expansion is
chosen too.

Once at startup the client asks GitHub whether a newer release exists and, if
so, shows its tag beside the version on the login screen. Nothing is
downloaded; **Check for new versions** under Interface → WoWee → Interface
turns it off.

`wowee --help` lists the command line's options. `--mcp` starts a server on
127.0.0.1 that lets another program see the game and play it, for playtests
([MCP server](docs/MCP_SERVER.md)); it is off otherwise.

If a MaNGOS realm advertises a world address that is unreachable from your LAN,
override only the host; the advertised port is preserved:

```bash
export WOWEE_REALM_HOST_OVERRIDE=192.168.1.50
```

Turtle WoW defaults to authentication build 7272. Older compatible servers can
use:

```bash
export WOWEE_TURTLE_AUTH_BUILD=7234
```

## Android

The Android client is the same tree built for arm64. It reaches the login
screen, character selection and the world, and is tested on a Pixel 9a.

Install `wowee-<version>-android-arm64.apk` from
[the latest release](https://github.com/IchbinkeinReh/WoWee/releases/latest). It
needs **Android 13 or newer** on **arm64**: Android's `libvulkan.so` only
exports the Vulkan 1.2/1.3 entry points the renderer uses from API 33. The APK
is signed with the debug key, so Android asks you to allow installation from an
unknown source.

### Game data on a phone

Extract on a desktop exactly as above. There is no need to extract on the
device. A full extraction is around 18 GB, so cut it down to a profile that
fits, then copy the result across:

```bash
tools/android/make_minimal_data.py --source ~/Data --out ~/Data-phone \
    --profile world --maps all
adb push ~/Data-phone/. /sdcard/wowee/
```

The trailing `/.` matters: push the **contents**, not the directory. The folder
should hold `manifest.json` or `expansions/<id>/manifest.json` directly; one
level of `Data/` in between is also found.

The app reads the data from `/sdcard/wowee` by default. On first start it asks
for access to all files, which it needs to read a folder outside its own, and
shows where it is looking. **Choose folder…** picks another folder; a long
press on the app icon and **Data folder** brings that screen back later. The
folder is not deleted with the app, so reinstalling keeps the data.

#### Or as one zip

One large file is often easier to get onto a phone than 200,000 small ones.
Zip the folder and let the app unpack it:

```bash
cd ~/Data-phone && zip -r -0 ../wowee-data.zip .
```

On the data screen, **Unpack a zip…** picks the zip with the system file
picker, wherever it is. A zip named `wowee-data.zip` in `Download/` or in the
data folder itself is offered without picking. The app unpacks it into the data
folder with a progress bar, then starts as if the folder had been copied in.
`manifest.json` may sit at the top of the zip, under `Data/`, or under one more
folder around that (`wowee/Data/manifest.json`); the app finds it.

The phone needs room for the zip and the unpacked data at once; the zip can be
deleted afterwards. `-0` stores rather than compresses, which unpacks faster
and costs little: most of the data is already compressed. Keep the app in front
while it unpacks - leaving it can get it stopped, and a stopped or cancelled
unpack removes what it wrote rather than leave half a data set.

| Profile | Size | Reaches |
|---|---|---|
| `login` | 787 MB | Login, character selection and creation. No world |
| `world --maps azeroth` | 7.5 GB | One continent |
| `world --maps all` | 12 GB | Every map |
| `full` | 18 GB | Everything, sound included |

A subset carries its own rewritten `manifest.json`, because that file is how the
client locates its data root. See [tools/android/README.md](tools/android/README.md)
for the profiles and how to check one.

### Touch controls

| Input | Action |
|---|---|
| Left thumb, left half | Move and strafe |
| Right thumb, right half | Drag to turn the view one to one; the character faces where it looks |
| Two fingers in one half | Zoom the camera |
| Tap | Target, interact, and everything in the interface |

A keyboard and mouse should work when attached, since SDL delivers them the same
way, but that is untested.

### Building it yourself

```bash
tools/build-android-deps.sh arm64-v8a          # OpenSSL, once
cd android && ./gradlew :app:assembleDebug     # needs ANDROID_HOME and NDK 28
```

Debug builds carry this project's own music; release builds leave it out, the
same split the desktop archives use. `adb logcat -s wowee` shows the client's
log, and `adb shell setprop debug.wowee.loglevel info` opens it up beyond
warnings.

## Container builds

Docker or Podman can build all supported targets without installing a host
toolchain:

```bash
./container/run-linux.sh    # build/linux/bin/wowee
./container/run-macos.sh    # build/macos/bin/wowee
./container/run-windows.sh  # build/windows/bin/wowee.exe
```

PowerShell equivalents are included. macOS defaults to ARM64; set
`MACOS_ARCH=x86_64` for Intel. See [Container Builds](container/README.md) for
all options.

## Experimental world editor

`wowee_editor` is an early-stage tool for experimenting with custom zones and
open, JSON-friendly formats. It is not yet a production-ready content pipeline.

```bash
cmake --build build --target wowee_editor
./build/bin/wowee_editor --data Data

# Batch conversion examples
./build/bin/wowee_editor --convert-m2 Creature/Bear/Bear.m2 --data Data
./build/bin/wowee_editor --convert-wmo World/WMO/Stormwind/Stormwind.wmo --data Data
```

Current work includes terrain editing, object placement, water, NPCs, quests,
lighting, and experimental AzerothCore export. Exported zones can load from
`custom_zones/` or `output/`, but formats and compatibility may change.

See the [editor format specification](tools/editor/FORMAT_SPEC.md) for the
custom binary and catalog formats.

## Controls

| Input | Action |
|---|---|
| `W` `S` | Move forward and back |
| `A` `D` | Turn; strafe while the right mouse button is held |
| `Q` `E` | Strafe |
| Mouse | Look or orbit camera |
| Left click | Target or interact |
| `Tab` | Cycle targets |
| `1`–`0`, `-`, `=` | Action-bar slots 1–12 |
| `B` / `C` / `P` / `N` | Bags / character / spellbook / talents |
| `L` / `M` / `O` / `H` | Quest log / map / social / player vs player |
| `Enter` or `/` | Open chat |
| `/unstuck` | Recover when terrain or WMO collision traps the character |
| `Escape` | Close windows, deselect, or open the game menu |
| `F1` | Performance HUD (debug builds only) |

Keys are listed and can be rebound in the game's **Key Bindings** panel, from
the menu `Escape` opens.

On Android the same actions are driven by
[touch controls](#touch-controls).

### Controller

A controller works on every platform the client runs on. The left stick moves,
the right stick looks and the triggers zoom. The bottom face button jumps and
the right one, like Start, acts as `Escape`. The other two face buttons and the
D-pad are action slots 1–6; hold the left bumper for 7–12. The right bumper
targets the nearest enemy, clicking the left stick toggles autorun, and clicking
the right stick sits (or dives while swimming). Back paddles - a Steam Deck's
L4, R4, L5 and R5, an Elite pad's P1 to P4, a DualSense Edge's - take slots
7–10 with nothing held.

**Back** switches the right stick to moving the pointer, for looting, gossip
and vendors: the bottom face button clicks and the left one right-clicks.

Buttons are named as the pad in hand names them - A, Cross or B for the same
button on Xbox, PlayStation and Nintendo pads - and the scheme is listed in the
**Key Bindings** panel, where it can be rebound. Look speed, inversion and
deadzone are under Interface → WoWee → Camera. A pad SDL does not recognise
can be described in a `gamecontrollerdb.txt` in the per-user data directory.

### Settings

Escape opens the game menu. This client's own settings sit under a **WoWee**
heading in the game's **Video**, **Sound** and **Interface** panels: Graphics,
Detail, Water, Ray Tracing, Upscaling and Display under Video, with the quality preset on
Graphics. View distance, shadow distance and MSAA have the largest performance
cost; FSR 3.1 or XeSS upscaling can improve frame rate on weaker hardware.

## Soundtrack

The client carries music of its own: the login theme, the track taverns open
their rotation on, and zone rotations that play alongside whatever your game
data provides - Elwynn, the Barrens, Booty Bay, Lordaeron, Stormwind and
Ironforge among them. **WoWee soundtrack** under Sound → WoWee → Sound turns it
off and leaves the zone music to the game's own files.

<p align="center">
  <a href="https://kelsidavis.bandcamp.com/album/wowee-soundtrack">
    <img src="assets/wowee-soundtrack.png" alt="WoWee Soundtrack cover" width="320" />
  </a>
</p>

[**WoWee Soundtrack**](https://kelsidavis.bandcamp.com/album/wowee-soundtrack) -
19 tracks, 56 minutes, available in lossless FLAC. The tracks are original
compositions and contain no Blizzard audio.

The files live in `assets/Original Music/`. Debug builds and the debug APK
carry them; release archives and the release APK leave them out to keep the
download small.

## Documentation

### Getting started

- [Quick Start](docs/quickstart.md)
- [Complete Build Instructions](BUILD_INSTRUCTIONS.md)
- [Server Setup](docs/server-setup.md)
- [Project Status](docs/status.md)
- [Asset Manager](docs/asset-manager.md) and [Upgraded Assets](docs/upgraded-assets.md)

### Internals

- [Architecture](docs/architecture.md)
- [Authentication](docs/authentication.md) and [SRP Implementation](docs/srp-implementation.md)
- [Packet Framing](docs/packet-framing.md) and [Realm List](docs/realm-list.md)
- [MCP Server](docs/MCP_SERVER.md)
- [Sky System](docs/SKY_SYSTEM.md)
- [Warden Quick Reference](docs/WARDEN_QUICK_REFERENCE.md) and [Implementation](docs/WARDEN_IMPLEMENTATION.md)

## Development and CI

WoWee uses C++20, CMake 3.15+, SDL3 and Vulkan 1.3. GitHub Actions builds
Linux x86-64/ARM64, Windows x86-64/ARM64, macOS ARM64/x86-64 and Android arm64
releases. Security checks include CodeQL, Semgrep, AddressSanitizer, and
UndefinedBehaviorSanitizer.

The codebase is split into focused rendering, networking, gameplay, asset, UI,
audio, and editor modules. Start with the [architecture guide](docs/architecture.md)
before making broad changes.

## Known limitations

- Warden modules are checked against Blizzard's signing key. A realm that
  signs its own module needs that key set as `wardenRsaModulus` in the
  expansion's `expansion.json`.

## License and references

WoWee source code is available under the [MIT License with an additional
restriction](LICENSE): it may not be used, in whole or in part, as the basis
for or a component of a commercial video game or other commercial game
product without written permission. Original music and audio assets are not
covered by the MIT terms at all and are reserved - see [LICENSE](LICENSE) and
[NOTICE](NOTICE). World of Warcraft and its assets are property of Blizzard
Entertainment, Inc.

- [WoWDev Wiki](https://wowdev.wiki/) - file-format documentation
- [TrinityCore](https://github.com/TrinityCore/TrinityCore) - server reference
- [MaNGOS](https://github.com/cmangos/mangos-wotlk) - server reference
- [StormLib](https://github.com/ladislav-zezula/StormLib) - MPQ library
