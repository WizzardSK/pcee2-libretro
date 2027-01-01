# PCEE2 — PCSX2 libretro core

![Libretro Core Builds](https://img.shields.io/github/actions/workflow/status/WizzardSK/pcee2-libretro/libretro_builds.yml?branch=libretro&label=core%20builds)

A [libretro](https://www.libretro.com/) core frontend for the current PCSX2
codebase, letting RetroArch (and other libretro frontends) run PS2 games with
an up-to-date emulation core.

Unlike [LRPS2](https://github.com/libretro/ps2) — a hard fork — this port
keeps the libretro layer *additive*: the emulation
core is tracked from [upstream PCSX2](https://github.com/PCSX2/pcsx2) with a
minimal set of hooks, so rebasing onto new upstream releases stays cheap.

The core reports the upstream PCSX2 version it is built from, so the version
RetroArch shows names the standalone PCSX2 the emulation code corresponds to —
currently **v2.9.138**. See [Upstream sync and versioning](#upstream-sync-and-versioning).

This project is not affiliated with or endorsed by the PCSX2 team.

## Status

| Area | Status |
|---|---|
| Boot + video (Vulkan, surfaceless) | ✅ working |
| Zero-copy Vulkan output (libretro HW render) | ✅ working, default on Vulkan |
| Software renderer (presented via Vulkan) | ✅ working |
| Audio (48 kHz / 44.1 kHz PSX mode) | ✅ working |
| Pad input (DualShock 2, 2 ports, analogs, pressure-sensitive buttons where the frontend reads them, Analog button = L3 + R3 or another combo, or none) | ✅ working |
| Savestates (`retro_serialize`) | ✅ working, deterministic |
| Memory cards | ✅ working (`<saves>/pcsx2/memcards`, or `<system>/pcsx2/memcards` with Memory Card Folder = System) |
| Core options (renderer, resolution, BIOS, fast boot) | ✅ working |
| PAL (50 Hz) / NTSC av_info | ✅ working |
| Fast-forward | ✅ working |
| OpenGL renderer | ✅ working (surfaceless EGL); falls back to OpenGL ES 3.2 where the frontend has only ES (Android, webOS, Switch 2) |
| paraLLEl-GS renderer (from LRPS2) | ✅ working, community-tested on Windows: a Vulkan compute renderer of the GS, with super sampling and high-res scanout. Needs a frontend with Vulkan context negotiation v2, as RetroArch has. The lightgun crosshair is not drawn with it |
| D3D11 / D3D12 renderers | ⚠️ in the Windows build, untested. D3D12 needs `dxcompiler.dll` (from the standalone PCSX2) beside RetroArch's executable; the core loads without it |
| Metal renderer | macOS. Metal copies frames to the frontend. The experimental shared surface mode requires an OpenGL core frontend and skips CPU readback. |
| RetroAchievements | ✅ via RetroArch (EE RAM exposed; log in to RetroAchievements in RetroArch settings) |
| Multitap (up to 8 controllers) | ✅ core option |
| Lightgun (GunCon 2 via USB) | ✅ core option, aimed by frontend lightgun/mouse; no crosshair with paraLLEl-GS |
| USB mouse (HID mouse) | ✅ core option, moved by the frontend's mouse |
| Other USB devices (wheels, mic, EyeToy) | ❌ not wired up |
| Namco System 246 / 256 arcade games (`.acgame`) | ✅ from [PCSX2x6](https://github.com/PS2Homebrew-arcade/pcsx2x6): Bloody Roar 3 plays on Linux aarch64. The intro movies stutter (the media is read synchronously). See [Namco System 246 / 256](#namco-system-246--256) |
| Start Core without content | ✅ opens the PS2 BIOS / System Menu and Memory Card Browser |
| Content reload / Close Content | ✅ core survives RetroArch's deinit/init cycles |
| Linux x64 / aarch64 builds (via CI) | ✅ aarch64 runs on a Chromebook (Adreno 618, Vulkan through Turnip) |
| Windows x64 build (MinGW cross-build, via CI) | ✅ community-tested (WRC 4, GTA SA, Killzone on Vulkan) |
| macOS arm64 build (via CI) | ⚠️ builds, untested — feedback welcome |
| macOS x86_64 build (via CI) | ⚠️ compiles + links, untested — feedback welcome |
| Android arm64-v8a / x86_64 builds (via CI) | ⚠️ build, untested — feedback welcome |
| webOS aarch64 build (via CI) | ⚠️ builds on the buildbot, never run on a TV — no Vulkan loader there, so it is the GLES path |
| iOS / tvOS builds (via CI) | ⚠️ build, never run — JIT needs an entitlement a stock install does not grant |
| Switch 2 build (libounce, via CI) | ⚠️ builds, untested; renders through OpenGL ES |

On the Vulkan renderer the core shares the frontend's `VkDevice` through
libretro context negotiation and hands over the rendered image directly, with
no GPU readback in the way. OpenGL can also copy into the frontend's
framebuffer on the GPU. Use `PCEE2_READBACK=1` to force readback for testing.

On macOS, select **Metal (OpenGL shared surface, experimental)** and restart
the content to use the Metal renderer with an OpenGL core frontend.
The GS renders into an IOSurface. The frontend thread imports that surface
and blits it to the current libretro framebuffer. The copy stays on the GPU.
This mode requires a desktop OpenGL 3.2 core context and does not draw the
software lightgun crosshair. For other video drivers choose the regular
**Metal** option, which sends the frontend pixels in system memory.

### Texture replacement packs

Select **Texture Replacements** under Graphics and restart the game.
**System** reads from `system/pcsx2/textures`. **Next to content** reads from
`textures` in the same folder as the disc image or playlist. In either
folder put `SERIAL.zip` with its `replacements/` entries, or use
`SERIAL/replacements/` for loose textures. Replace `SERIAL` with the disc
serial. The core leaves texture dumps in the system folder. **Default**
keeps the existing PCSX2.ini settings, including the default of no
replacements without a configuration file.

## Download

Through RetroArch: **Online Updater → Core Downloader → PCEE2**. The libretro
buildbot builds this branch nightly for Windows x64, Linux x64 and aarch64,
macOS x64 and arm64, Android arm64-v8a and x86_64, webOS aarch64 and Switch 2
(libounce), so what it hands out is always the current tree. iOS and tvOS build there too, but as
jobs that are allowed to fail - see the table above for what that means. There are no releases here on purpose: another place
to download from is another place to be out of date.

macOS needs the quarantine flag cleared once:
`xattr -cr ~/Library/Application\ Support/RetroArch/cores`.

Per-commit builds are available as artifacts of the
[Libretro Core Builds](https://github.com/WizzardSK/pcee2-libretro/actions/workflows/libretro_builds.yml)
workflow — that is also where to get a build of a branch, or one for a target
the buildbot does not cover.

## Setup

1. Put a PS2 BIOS dump into `<retroarch system dir>/pcsx2/bios/`.
2. Optional: copy the `resources` directory from a PCSX2 installation of the same version (or from `bin/resources` of this repo) to `<retroarch system dir>/pcsx2/resources/`. The shaders and fonts the core cannot start without, and the `GameIndex.yaml` game database that carries the per-game fixes, are all compiled into it, so this only adds the remaining optional files; `PCEE2_EXTERNAL_RESOURCES=1` makes the on-disk copies win over the built-in ones, which is how you use a newer game database than the one the core was built with.
3. The built-in game patches (including the widescreen / no-interlacing options) are compiled into the core from [pcsx2_patches](https://github.com/PCSX2/pcsx2_patches), so nothing needs downloading; with `PCEE2_EXTERNAL_RESOURCES=1` a `patches.zip` in `<retroarch system dir>/pcsx2/resources/` is used instead. Of those, only the widescreen and no-interlacing patches are applied, by their options. Your own `.pnach` files in `<retroarch system dir>/pcsx2/patches/` (named after the game's serial and CRC, as in standalone PCSX2) are applied whole: every patch in them is on, also the named ones (`[60 FPS]` and the like) that standalone PCSX2 turns on one by one in a game's properties.
4. Start the core without content to open the PS2 BIOS / System Menu, or load a disc image (`.iso`, `.chd`, `.cso`, `.gz`, `.bin`, `.mdf`, `.nrg`, `.elf`) with the core.
5. Optional: copy your standalone `PCSX2.ini` to `<retroarch system dir>/pcsx2/inis/PCSX2.ini` — the core adopts its emulation settings (EmuCore, speed hacks, CPU, GS, game fixes, memory cards, DEV9 network/HDD) as the baseline. Core options still override their respective settings.

Memory cards live in `<retroarch save dir>/pcsx2/memcards/` (core option Memory Card Folder = System: `<retroarch system dir>/pcsx2/memcards/`, where earlier builds kept them); savestates metadata, cache, etc. under `<retroarch system dir>/pcsx2/`.

### Namco System 246 / 256

The arcade boards built on the PS2 run from an `.acgame` file, the way [PCSX2x6](https://github.com/PS2Homebrew-arcade/pcsx2x6) (whose board emulation this is) runs them: an INI naming the game ID, the media image (CD/DVD/HDD as `.chd`), the dongle as a `.ps2` memory card image, and the `proverb.elf` bootloader, usually in a folder named after the game ID beside the `.acgame`. The [PCSX2x6 Arcade Collection](https://archive.org/details/pcsx2x6-collection) is laid out that way.

- The board's BIOS (`r27v1602f.7d` with its `.mec` and `.nvm`, zone COH-H) goes into `<retroarch system dir>/pcsx2/bios/` with the PS2 BIOS. An `.acgame` always runs on it, and a PS2 game never gets it picked.
- The dongle next to the game is copied into the memory card folder at every start (the game writes to it), and memory card slots 1 and 2 go back to your own cards when the game ends.
- Everything arcade is switched on only while an `.acgame` runs; a PS2 game runs as before.

Controls (the JVS I/O board): each game's buttons sit where its PS2 port has them. Select inserts a coin, Start starts, L3 is the service switch and R3 toggles the test switch. Driving games steer with the left stick or the D-pad, R2 is the accelerator and L2 the brake. Taiko: Left / B on the drum's face, L / R on its rim. Light gun games take the frontend's light gun, with Reload as a shot beside the screen; the service switch is there also the gun's third auxiliary button (Aux C), the D-pad (a pad's or the gun's) moves through the service menu, and the Lightgun Crosshair option draws a crosshair where each gun aims. The first player can also use the keyboard: arrows, J / K / L / I, Backspace for a coin, Return to start.

## Building (Linux)

```sh
# distro packages (Ubuntu/KDE neon)
sudo apt install -y cmake ninja-build clang liblz4-dev libwebp-dev \
  libcurl4-openssl-dev libpcap-dev libfontconfig-dev libudev-dev \
  libx11-dev libxrandr-dev extra-cmake-modules libwayland-dev libegl-dev libdbus-1-dev

# deps not packaged usably by distros (SDL3, plutovg, plutosvg, rapidyaml,
# libbacktrace, shaderc — Ubuntu's libshaderc_combined.a is not self-contained):
bash pcee2-libretro/scripts/build-deps-linux.sh "$PWD/deps"

cmake -B build-libretro -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DENABLE_QT_UI=OFF -DENABLE_TESTS=OFF -DENABLE_LIBRETRO=ON \
  -DCMAKE_PREFIX_PATH=$PWD/deps \
  -DSHADERC_STATIC=ON -DSHADERC_LIBRARY=$PWD/deps/lib/libshaderc_combined.a
ninja -C build-libretro pcee2-libretro
# -> build-libretro/bin/pcee2_libretro.so
```

Windows (MSVC) and macOS use the matching static dependency scripts in
`pcee2-libretro/scripts/` — see `.github/workflows/libretro_builds.yml` for
the exact steps on all three platforms.

## Core options

| Option | Values | Notes |
|---|---|---|
| BIOS | auto / discovered images | restart required |
| Fast Boot | enabled / disabled | restart required |
| Memory Cards | Slot 1/2 enabled / disabled + discovered `.ps2` cards | applies immediately; scanned from the Memory Card Folder |
| Renderer | Vulkan / paraLLEl-GS / OpenGL / Metal (macOS) / Software | applies on the fly; between the hardware APIs, and to or from paraLLEl-GS, at the next start of the content |
| paraLLEl-GS options | Super Sampling, High-Res Scanout, Super-Sampled Textures, Sharp Backbuffer, Force Texture LOD0 | paraLLEl-GS only, apply on the fly |
| Internal Resolution | 1x–6x | Change during play. The exact frame size depends on the game and video mode. |
| Blending Accuracy | Minimum–Maximum | default Basic |
| Texture Filtering | Nearest / Bilinear (PS2/Forced/Forced-no-sprites) | default PS2 |
| Trilinear Filtering | Auto / Off / PS2 / Forced | |
| Anisotropic Filtering | Off–16x | |
| Dithering | Off / Scaled / Unscaled / Force 32-bit | default Unscaled |
| Hardware Mipmapping | enabled / disabled | |
| Deinterlacing | Automatic + 8 manual modes | default GameDB-driven |
| FXAA | enabled / disabled | |
| CAS (sharpening) | Disabled / Sharpen Only + sharpness 10–100 | |
| Aspect Ratio | Auto / 4:3 / 16:9 | Auto follows widescreen patches |
| Widescreen Patches | enabled / disabled | built-in 16:9 patches |
| No-Interlacing Patches | enabled / disabled | built-in progressive patches |
| Cheats | enabled / disabled | `.pnach` cheats from `system/pcsx2/cheats/`, named after the game's serial and CRC; every cheat in them is on |
| EE Cycle Rate | 50%–300% | speed hack, may break games |
| EE Cycle Skip | Disabled–Maximum | speed hack, may break games |
| Multitap | Disabled / Port 1 / Port 2 / Both | up to 8 players, restart recommended |
| Lightgun (GunCon 2) | Disabled / USB 1 / USB 2 / Both | aim via frontend lightgun input, restart required. Gun Reload shoots offscreen; the calibration shot (Time Crisis calibration screens) is Gun Trigger + Gun Reload together, or R3 |
| Lightgun Crosshair | Disabled / White / Red / Green / Blue / Yellow | draws a crosshair where the GunCon 2 aims, restart required |
| USB Mouse | Disabled / USB 1 / USB 2 | a USB mouse for the games that take one (Police 24/7), moved with the frontend's mouse of the matching controller port, restart required; a port with the Lightgun keeps the gun |
| Rumble | enabled / disabled | DS2 vibration via frontend rumble |
| Analog Axis Scale | 100–150% | default 133% (DualShock 2 response) |
| Analog Deadzone | 0–30% | inside the emulated pad |

The Memory Cards category exposes the two standard PS2 slots and lists only
existing `.ps2` files found when the core options are registered. If the
directory is empty, the Card selectors are omitted for that run; PCSX2 keeps
its normal `Mcd001.ps2` / `Mcd002.ps2` defaults and creates missing cards
through its existing memory-card path. Changing Enabled or Card selection while
content is running is applied immediately through PCSX2's native memory-card
configuration path; no core or content restart is required. The candidate list
is still captured when the core options are registered.

All graphics options map directly onto the corresponding standalone PCSX2
settings; anything not exposed yet runs at the standalone default (including
automatic per-game fixes from the GameDB).

## Architecture notes

- The frontend (`pcee2-libretro/Libretro.cpp`) is modeled on upstream PCSX2's `pcsx2-gsrunner`:
  a dedicated CPU thread runs the `VMManager::Execute()` loop, and
  `Host::PumpMessagesOnCPUThread()` paces it 1:1 against `retro_run()`.
- Frames leave the GS thread through `VKLibretro`
  (`pcsx2/GS/Renderers/Vulkan/VKLibretro.cpp`), which publishes the rendered
  `VkImage` to `retro_run()` for `set_image`; the fallback path uses
  `GSSetFramebufferReadback()`, a double-buffered readback on the GS thread
  added for this port (`GSRenderer.cpp`).
- Audio is pulled from a custom `AudioStream` registered through
  `SPU2::CustomOutputStreamFactory`.
- Savestates use `SaveState_ZipToBuffer`/`SaveState_UnzipFromBuffer`
  (in-memory variants of the existing zip paths).
- The CPU thread and PCSX2's process-level state (signal handlers, JIT
  memory) live for the whole core lifetime and are reused across
  RetroArch's deinit/init content cycles, mirroring the Qt frontend's
  lifetime model.
- Core modifications beyond these hooks are intentionally minimal; see
  `git log --oneline pcsx2up/master..libretro -- pcsx2/ common/` for the
  full delta (`pcsx2up` = the PCSX2 remote, see below).

## Upstream sync and versioning

`pcee2-libretro/upstream.version` records the upstream PCSX2 release the
emulation code is merged up to. The build reads it and reports that version as
the core version — in RetroArch's core info, in the Vulkan application version
and in the version stamped into savestates — instead of describing pcee2's own
git tags, which say nothing about which PCSX2 is inside. `bin/resources` from
the same PCSX2 version is the matching set.

Syncing to a newer PCSX2:

```sh
git remote add pcsx2up https://github.com/PCSX2/pcsx2.git   # once
git fetch pcsx2up master --tags
git merge pcsx2up/master
# then bump PCSX2_VERSION / PCSX2_COMMIT in pcee2-libretro/upstream.version
# to `git describe --tags pcsx2up/master` and its commit
```

CMake warns when the recorded commit is not an ancestor of the tree being
built, so a forgotten bump shows up in the build log.

## License

GPL-3.0+, same as PCSX2. All emulation code is the work of the
[PCSX2 team and contributors](https://github.com/PCSX2/pcsx2/graphs/contributors).
