# Road Rash 64 port notes

The runtime is the one from the
[California Speed Dreamcast port](https://github.com/rpf16rj/california-speed-dc), whose
[docs](https://github.com/rpf16rj/california-speed-dc/tree/main/docs) explain the shared parts
(threads and scheduler, ROM streaming, the F3DEX2 → PowerVR2 renderer, AICA voices, profiling).
This file covers what Road Rash 64 needed on top of it.

## The game, as the port sees it

| | Road Rash 64 | California Speed (for comparison) |
| --- | --- | --- |
| ROM | 32 MiB | 16 MiB |
| Microcode | F3DEX2 NoN 2.05 | same |
| Scheduler | stock libultra (`__scYield`) | same |
| Audio | libmus (`MusStartSong`) on the **n_audio** library: `n_alSyn*`, `n_aspMain` | libultra `alSyn*` |
| Output rate | 44100 Hz (`osAiSetFrequency`) | 22050 Hz |
| Memory | Uses the Expansion Pak when `osMemSize` says 8 MiB | 4 MiB |
| Saves | Controller Pak through `osPfs*` | Controller Pak |
| Music | Long streamed tracks | Sequences |

## Boot

- **Idle thread**: after starting the game thread it lowers its priority and spins on
  `j 0x8000A050`. A hook makes it sleep in the KOS scheduler instead (`pause_self`).
- **TV type** must be NTSC; the game halts at `0x8000A078` otherwise.
- **Unnamed libultra functions**: `osCreateMesgQueue` at `0x80088EC0` was not named in the
  symbol file, so the game ran its own copy, which sets a queue's thread list to
  `&__osThreadTail` instead of NULL and broke the runtime's message queues (black screen, no
  graphics task ever ran). It is named in `symbols/` here so N64Recomp routes it to the runtime.
  When a recompiled game hangs at boot, look for libultra functions the symbol file misses.
- **ROM cache size**: the page table was sized for a 16 MiB ROM; reads above 16 MiB failed, the
  heap got a garbage size and the allocator spun forever (black screen #2). Now 1024 × 32 KiB pages.
- Boot breadcrumbs (`[RR64 BOOT] calling …`, hooks in `game_thread_entry`, the same call sites
  the PC port traces) and a stall report (threads, queues and the last blocking receive when no
  frame arrives for 3 s) found both black screens from the log alone.
- `0xB1FFxxxx` polling loops in the ROM are development-cartridge debug I/O; they are never
  reached.

## Memory: the Expansion Pak

The game picks smaller heaps when `osMemSize` is 4 MiB. The runtime reserves 8 MiB of RDRAM and
writes 8 MiB to `osMemSize` (`0x80000318`), so the game always runs in Expansion Pak mode. The
in-RAM ROM cache was reduced to fit (the Dreamcast has 16 MiB in total).

## Audio: n_audio

Road Rash 64 uses the n_audio variant of the synthesizer, whose functions take no synth argument.
They were identified by the `AL_FILTER_*` event type each one posts, and hooked at entry like the
`alSyn*` functions in California Speed (addresses in `rr64_dc.toml`):

| Function | Address | Event |
| --- | --- | --- |
| `n_alSynStartVoice(voice, wavetable)` | `0x80087120` | `0xE` |
| `n_alSynStopVoice(voice)` | `0x800871B0` | `0xF` |
| `n_alSynSetPitch(voice, pitch)` | `0x80086FE0` | `7` |
| `n_alSynSetVol(voice, vol, t)` | `0x80087070` | `0xB` |
| `n_alSynSetPan(voice, pan)` | `0x80086F50` | `0xC` |
| `n_alSynSetFXMix(voice, fxmix)` | `0x80086EB0` | `0x10` |

`n_alSynAllocVoice` (`0x80086CC0`) steals voices by zeroing `pvoice`, which the AICA side
follows.

- **Music sounded like bass only**: the game sets the AI to 44100 Hz while the synthesizer code
  assumed 22050, so every pitch was off by an octave. The output rate now comes from
  `osAiSetFrequency`.
- **The music tracks are single long samples**, far longer than the 65534 samples an AICA channel
  can address: they are decoded into a ring in sound RAM ahead of the play position (streaming).
- **The audio thread froze after 5 tasks** with California Speed's emulated `osSpTaskYield`;
  Road Rash 64 does not need it (`g_dc_fake_yield = 0`).
- Each song plays alone in a loop per stage, as on the N64.

## Renderer differences

- **Models invisible on the bike/track select screens**: Road Rash 64 puts the whole perspective
  into the modelview matrix and leaves the projection identity, so the orthographic test must look
  at the combined matrix (its `w` column), not at the projection alone.
- **Select-screen backdrop** is drawn *after* the model as a depth-compared rectangle at primitive
  depth `0x7fff`: rectangles honour the primitive depth.
- **Rider against the road**: the rider uses its own projection and the N64 compares `z/w`, not
  `1/w`. Each vertex gets `dk = |B|` from the MVP (`z = A·w + B`) and the PVR depth is
  `dk · 1/w`; primitive depth maps to `2·(1 − pd/32736)`.
- **Z-compare-off 3D drawn after the course** is scenery here (`g_dc_zoff_3d_overlay = 0`); in
  California Speed it was the HUD.

## Saves: a virtual Controller Pak

N64Recomp leaves the `osPfs*` functions to the runtime. `src/dc_pfs.cpp` implements them on a
32 KiB pak image per controller, following the model of the PC port's virtual Controller Pak (16
files, 123 pages of 256 bytes). `dc_runtime.cpp` loads the image from `/vmu/a1/RR64PAK` and writes
it back a moment after it changes. The file is compact ("DCP2": a page bitmap plus only the
pages in use), so it takes a few VMU blocks instead of the 65 of the whole 32 KiB image, and it
carries a save icon. Old full-size saves still load.

## Rumble

The game only drives the motor when the controller holds a Rumble Pak, but on the Dreamcast the
controller holds the VMU (used as the Controller Pak). Gameplay writes a per-controller countdown
at `0x800B0AA8 + 2·ch` when the rider crashes or is hit, and `func_8000B4E0` decrements it once per
frame; a hook there drives the Puru Puru (Jump) Pack from that countdown.

## Controls

The bike accelerates with N64 **Z** and A is the wheelie, so the Dreamcast R trigger is mapped to
Z. The first build mapped A to A and the bike "did not move".

## Performance

Races run at ~43-50 fps in Flycast and between ~18 and 40+ fps on a real console. Most of the
CPU goes to the renderer, as in California Speed. Two experiments that did not help:

- Releasing the frame buffer early to the render thread (`g_rr64_early_fb`): no gain, left off.
- Building the PVR lists in RAM and sending them by DMA (`-DDC_GFX_RAM_LISTS`): no gain on the
  console, and the only hardware wait in the frame. The freeze at the end of a race (Big Game,
  race 6) stopped once the renderer went back to store queues.

## Start menu, notices and reset

- `src/dc_menu.cpp` runs before the PVR starts and draws with the BIOS font. `src/dc_cheats.cpp` holds what
  is specific to the game; its hooks are at the end of `rr64_dc.toml`. Nothing touches the save.
- A hook that calls a game function must pass the real recompiler context: a zeroed one has no valid
  stack.
- Restarting with Start + A + B + X + Y used `arch_exit()`, which destroys the calling game thread and
  ended on the crash screen. `dc_reset_poll` now runs on the watchdog thread, waits for VMU writes and
  resets the console through `0xA05F6890`.
- Texture memory is only freed after the previous frame has finished rendering (`tex_vram_fence`):
  `pvr_wait_ready` returns while the PVR may still be reading those textures.

## Debugging on a real console

- `src/dc_crash.cpp` draws exceptions, failed asserts and hangs on the TV (PC, PR, TEA, threads,
  stack). Resolve the addresses with `sh-elf-addr2line -f -e roadrash64.elf <addr>`.
- It also fixes a crash class that only exists on hardware: KOS starts threads with FPSCR = 0, so
  a denormal float raises the FPU exception and KOS's default handler skips the instruction,
  losing the branch when it sits in a delay slot. The handler sets DN and retries.
- `tools/dcload_run.sh` loads the game over the network and shows its console output.
- A release build must not print boot messages next to VMU file system messages: the serial
  output stopped when they collided, so the boot and allocation traces only print when
  `RR64_VERBOSE` is set to 1 in `src/dc_runtime.cpp`.
