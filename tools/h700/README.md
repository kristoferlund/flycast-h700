# Flycast for the Allwinner H700

Performance work for handhelds with four Cortex-A53 cores at 1.4 GHz and a Mali-G31 (Anbernic RG35XX and RG40XX families).
The result is the libretro core `flycast_libretro.so`. All the optimisations keep the emulation exact: no frame skipping, no lower
resolution, no changed clock, DSP on.

## Result

Anbernic RG40XX V, Sonic Adventure (USA), 640x480, per-triangle sorting, DSP on. 100% is the speed of the console.

| Scene | Flycast b515623 | this branch |
|---|---|---|
| Station Square at night, the heaviest scene found | 59% | 133% |
| Second scene | 98% | 267% |
| 82 s from power on, with Vblank Pacing | – | 168% on average |

The results of other games are in the [main README](../../README.md). In the 82 s run, 4 seconds are below 100% while the console starts, and 1 when the game
restarts itself: all the code must be compiled again.

## What changed

- **SH4 recompiler:** 4 GB guest address space with one instruction per access, code scheduled for in-order cores, idle loops
  skipped with exact timing, no code checks for pages that also hold data, shorter block exits.
- **Windows CE games:** each address space has a 4 GB view of the guest memory, whose pages are mapped at the first access. The
  ARM7 and the mixer run on a worker thread in batches of 32 samples. A build with `-DAICA_THREAD_TEST` does the same work without
  the thread: picture and sound must be the same. `FLYCAST_NO_VIEWS=1` turns the views and the thread off.
- **Threads:** the AICA DSP and the display list parser have their own threads (`Threaded DSP`, `Threaded Parsing`).
- **OpenGL ES:** smaller vertices, 16-bit indices, buffers that never wait for the GPU, translucent triangles with the same state
  drawn together when that can't change the picture.
- **Reliability:** no deadlock when the emulation stops with Vblank Pacing, threads stopped when the context is destroyed, memory
  card files written at once.

## Settings

The frontend must set `reicast_vblank_pacing` to `enabled` if it runs one frame per display refresh. The defaults are right for the rest.
A frontend that swaps the display for each `retro_run()` should not swap when the core repeats a frame (`video_refresh` with `NULL`):
that swap waits for the display and takes the time that the next picture needs.

## Tools

Build the runner on the target or in an aarch64 container: `g++ -O2 -std=c++17 dcbench.cpp -o dcbench -lEGL -lGLESv2 -ldl`

- `check.sh`: picture and sound are the same as with another core. Run it for each change against upstream.
- `stress.sh`: save states, loads, resets and reloads at random moments. The threads aren't covered by `check.sh`.
- `ab.sh`: speed.
- `jithot.py`: which guest blocks use the time, from a build with `-DJIT_DUMP` and `perf`.

Start each emulator in its own container if several run at once with an older core: they share memory if they start together.

## Make a release

Push a tag: `git tag -a libretro-1.2 -m "..." && git push origin libretro-1.2`. GitHub Actions (`.github/workflows/libretro.yml`) then builds the
core for x86_64 and aarch64, and makes a release with both, their complete source and the hashes. It takes about 5 minutes. `packaging/h700/build.sh` is the same build.
