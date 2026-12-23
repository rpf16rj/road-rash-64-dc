# Road Rash 64 for Sega Dreamcast

> [!NOTE]
> This project was built with heavy help from an AI coding assistant (Claude): most of the code
> and this documentation were written by it, directed and play-tested by a human on Flycast and
> on a real Dreamcast. Expect rough edges.

An unofficial port of **Road Rash 64** (Nintendo 64, THQ / Pacific Coast Power & Light, 1999) to
the **Sega Dreamcast**. The original game code is statically recompiled from the N64 ROM into C
with [N64Recomp](https://github.com/N64Recomp/N64Recomp), then linked against a Dreamcast runtime
written for [KallistiOS](https://github.com/KallistiOS/KallistiOS). The runtime started as a copy
of the [California Speed Dreamcast port](https://github.com/rpf16rj/california-speed-dc) and shares
its design:

- a **PowerVR2 renderer** that interprets the game's F3DEX2 display lists directly on the PVR;
- an **AICA synthesizer** that plays the game's music and sound effects on the Dreamcast's
  hardware voices (the long music tracks are streamed);
- an **N64 OS layer** (threads, message queues, VI retrace, PI/SI/AI, scheduler), controller,
  **Controller Pak** saves on the VMU and **Rumble** on the Jump Pack;
- the **Expansion Pak** (8 MiB) always present;
- a **VMU screen** with the game's logo, plus a colour version for the DreamColor Plus controller.

**This repository contains no game data and no game code.** You need your own copy of the ROM; the
build turns it into C locally. Do not share the generated code, the ROM or the built disc image.

## Status

| Area | State |
| --- | --- |
| Boot, menus, races | Playable in Flycast and on a real Dreamcast (GDEMU), full Big Game career tested |
| Frame rate | Races ~43-50 fps in Flycast; on a real console between ~18 and 40+ fps depending on the scene |
| Graphics | Correct in the tested races and selection screens |
| Start menu | Before the game: start normally or with everything unlocked, plus cheats (health, bike damage, weapons, stronger hits, moon gravity, frozen rivals). Nothing is written to the save. The menu text is in Portuguese |
| Music / SFX | Hardware AICA voices; the music tracks are streamed from the ROM |
| Saves | Controller Pak emulated on the VMU (`/vmu/a1/RR64PAK`, compact: only the used pages, a few blocks) |
| Rumble | Driven from the game's crash/hit countdown onto the Jump Pack; not yet confirmed on hardware |
| VMU screen | Pixel version of the logo on every VMU; colour image for DreamColor Plus |
| Real hardware | Plays; crashes and hangs are drawn on the TV (see [docs/PORT_NOTES.md](docs/PORT_NOTES.md#debugging-on-a-real-console)) |

## What you need

- **The ROM**: *Road Rash 64 (USA)* v1.0, `.z64` (big-endian) byte order,
  SHA-1 `87727a298f583ec8325f5655088ff21e37b335b2`. A `.v64` (byte-swapped) dump has to be
  converted to `.z64` first.
- **N64Recomp** built from source: <https://github.com/N64Recomp/N64Recomp>.
- **KallistiOS** with the `sh-elf` toolchain (KOS 2.x). Default environment script:
  `/opt/toolchains/dc/kos/environ.sh` (override with `KOS_ENV=`).
- `mkisofs`/`genisoimage`, `git`, `cmake` and a C++ compiler (the build script fetches and builds
  [img4dc](https://github.com/Kazade/img4dc)'s `cdi4dc` once).
- Python 3 with Pillow only if you want to regenerate the VMU screen.

On Windows, a WSL2 distribution with KallistiOS works fine (that is how this port was developed).

## Building

```bash
# 1. Put your ROM in the repo root
cp "/path/to/Road Rash 64 (USA).z64" roadrash64.z64

# 2. Translate the game code to C (writes RecompiledFuncs/, git-ignored)
N64RECOMP=/path/to/N64Recomp tools/generate.sh

# 3. Build the ELF and a self-booting CDI
BUILD_FLAGS=-DDC_NO_PERF tools/build.sh      # release build
tools/build.sh                               # development build with statistics on serial
```

The result is `roadrash64.cdi` (runs in Flycast/Redream, or burn it / load it with an ODE such as
GDEMU) and `roadrash64.elf` / `roadrash64_stripped.elf` (for dc-load). The CDI **contains the
ROM** (the port streams it from the disc), so it is for your own use only.

`tools/generate.sh` checks the ROM's SHA-1 and that every hook from `rr64_dc.toml` landed in the
generated code.

### Build flags (`BUILD_FLAGS=`)

| Flag | Effect |
| --- | --- |
| `-DDC_NO_PERF` | Release build: only prints `[RR64] N fps` every 5 s. Without it the serial port gets per-second statistics and a sampling profiler. |
| `-DRR64_AUTOPLAY` | Test build: scripted input that goes from the title screen into a race and keeps accelerating, for unattended measurements. |
| `-DDC_LITE` | Lighter scenery (level-of-detail and draw-distance bias). |
| `-DDC_GFX_RAM_LISTS` | Experimental: build the PVR lists in RAM and send them by DMA instead of store queues (no gain on a real console, and suspected of an end-of-race freeze). |
| `-DDC_NO_BACKCULL`, `-DDC_NO_TEXFAST`, `-DDC_GFX_DEBUG_EVERY=N` | Renderer diagnostics, as in the California Speed port. |

### Full-size disc and cover

`CD_MB=700 tools/build.sh` puts a dummy file in front of the game, so its files sit on the outer edge
of a CD-R, where the drive reads faster (`tools/fill_cd.sh`). Without it the CDI is small.

`disc/iplogo.png` ("not for sale", shown on the SEGA licence screen) and the community-port notice
over the first screens come from `tools/make_notice.py`. If you put your own 256x256 cover in
`disc/0GDTEX.PVR` it goes on the disc for GDMenu. openMenu does not read it: it looks up the product
number (`DCRR64`) in its own `BOX.DAT` and `ICON.DAT`, which GDMENU Card Manager can fill from the
disc (Art > Assign > Import From Disc).

### Testing on a real Dreamcast over the network

With a Broadband Adapter or a W5500 network adapter, `tools/dcload_run.sh <dreamcast-ip>` sends
`roadrash64_stripped.elf` to a console running
[kos-tool](https://github.com/andressbarajas/kos-tool)'s `dc-load-ip`, serves the ROM over the
network as `/pc/roadrash64.z64` and shows the game's console output (also saved to
`dcload_console.log`).

### VMU screen and DreamColor Plus

`src/dc_vmu_art.h` is the 48x32 frame drawn on every VMU, drawn by hand in
`tools/make_vmu_art.py`. Running `python tools/make_vmu_art.py <logo image>` regenerates it and,
from your own copy of the game's logo (not included), writes the **DreamColor Plus** colour image
under `dreamcolor_vmu/`: a 240x210 RGB565 `.raw` named after the frame's hash (FNV-1a 32 of the
192 bytes the game sends) and the `game_signatures.csv` line to add on the controller's SD card.
The controller only shows the colour image when the frame the game sends matches that hash, so
rebuild the game after regenerating.

## Controls

| Dreamcast | Nintendo 64 | In the game |
| --- | --- | --- |
| R trigger | Z | Accelerate |
| L trigger or B | B | Brake |
| A | A | Wheelie / confirm |
| X | C-Left | Attack left |
| Y | C-Right | Attack right |
| Start | Start | Pause |
| Analog stick / D-pad | Stick / D-pad | Steering / menus |
| Start + A + B + X + Y | | Restart the console |

## Documentation

- [docs/PORT_NOTES.md](docs/PORT_NOTES.md): what is specific to Road Rash 64 (boot, memory,
  audio library, renderer differences, saves, rumble), the bugs met and how they were fixed.
- The California Speed port's [docs](https://github.com/rpf16rj/california-speed-dc/tree/main/docs)
  describe the shared runtime: architecture, renderer, audio, performance and debugging.

## Repository layout

```
rr64_dc.toml          N64Recomp configuration: ROM, symbols, stubs, Dreamcast hooks
symbols/              Function symbols for the US ROM (from linkssy2/RoadRash64Recompiled)
src/dc_runtime.cpp    N64 OS layer, ROM cache, threads/scheduler, input, VMU, rumble, native helpers
src/dc_gfx_pvr.c      F3DEX2 display list interpreter for the PowerVR2
src/dc_aica_synth.cpp libultra n_audio synthesizer (n_alSyn*) on AICA hardware voices, streaming
src/dc_rsp_audio.cpp  Native audio HLE (ABI1) and AI pacing
src/dc_pfs.cpp        Controller Pak file API (osPfs*) on a pak image kept on the VMU
src/dc_crash.cpp      FPU denormal fix for real hardware, on-screen crash and hang report
src/dc_vmu_art.h      VMU screen (generated by tools/make_vmu_art.py)
include/              recomp.h for 32-bit SH-4, ultra64 types, N64Recomp runtime headers
src/dc_menu.cpp       start menu; src/dc_cheats.cpp has what each option does
src/dc_notice.h       community-port notice over the first screens
tools/fill_cd.sh      700 MB disc with a dummy file
tools/generate.sh     ROM → RecompiledFuncs/
tools/build.sh        RecompiledFuncs + src → roadrash64.elf → roadrash64.cdi
tools/dcload_run.sh   Send the ELF to a Dreamcast running dc-load-ip and show its console
tools/make_vmu_art.py VMU screen and DreamColor Plus image
```

## Credits

- [linkssy2/RoadRash64Recompiled](https://github.com/linkssy2/RoadRash64Recompiled): the
  N64Recomp PC port. Its symbol file, boot stubs, virtual Controller Pak model and research are the
  foundation of this port.
- [N64Recomp](https://github.com/N64Recomp/N64Recomp) and
  [N64ModernRuntime](https://github.com/N64Recomp/N64ModernRuntime) by Wiseguy and contributors
  (headers under `include/librecomp` and parts of `include/recomp.h` derive from them, MIT).
- [ideka/cspeed](https://github.com/ideka/cspeed) and the Dreamcast ports of Super Mario 64,
  Mario Kart 64 and Star Fox 64, whose techniques the California Speed runtime adapted.
- [KallistiOS](https://github.com/KallistiOS/KallistiOS), [img4dc](https://github.com/Kazade/img4dc)
  and [kos-tool](https://github.com/andressbarajas/kos-tool).

## License

GPL-3.0 (see [LICENSE](LICENSE)), the same as the upstream PC port this work builds on.
Road Rash 64 is © its respective owners; this project is not affiliated with or endorsed by them.
