# Dreamcast in Romakase

The branch [`dreamcast`](https://github.com/kristoferlund/romakase/tree/dreamcast) of `kristoferlund/romakase` adds the Dreamcast to the PC
and H700 images, in one commit on top of `main`: [see the changes](https://github.com/bjarneo/romakase/compare/main...kristoferlund:romakase:dreamcast).

## Add it

1. Merge the branch:

   ```
   git pull https://github.com/kristoferlund/romakase dreamcast
   ```

2. Build the images as usual. The core is not compiled: its package downloads a
   [release of this fork](https://github.com/kristoferlund/flycast-h700/releases) and checks the SHA-256.
3. Optional: add the artwork. Put a scene of 1536 by 1024 in `packages/romakase-theme/art/scenes/dreamcast.webp`, and change `sushi-bar` to
   `dreamcast` in the Dreamcast line of `packages/romakase-ui/app/config.cpp`. Until then, the menu shows the sushi bar.

Games go in `roms/dreamcast/` as `.chd` or `.cdi`, or as `.gdi` in a folder of their own. A BIOS is optional.

## What the commit contains

- `packages/libretro-flycast-fork/PKGBUILD`: installs the core for x86_64 or aarch64. This is the only new package.
- `config/`, `scripts/build-h700.sh`, `config.cpp`: one entry each for the system and the package.
- `player.cpp`: does not swap the display when the game repeats a picture. Many games draw 30 pictures per second, and the
  extra swap takes the time that the next picture needs. Only for the Dreamcast, and needed for full speed on the H700.
- `core_audio.cpp`: fills the audio buffer again at once after a gap. Only for the Dreamcast.
- `library.cpp`: finds `.gdi` games in folders, and hides the system in an image without the core.

## Why not the package of Arch Linux?

`libretro-flycast` of Arch Linux only exists for x86_64. It plays, but it hung each time the Romakase player closed a game (3 of 3, on emulated
PC hardware). Flycast has a thread that still runs when the player removes the core. This fork stops that thread first.

## Update the core later

Change `pkgver` and the two hashes in the `PKGBUILD`. The hashes are in `SHA256SUMS` of the release.
To check that GitHub built a file from this repository: `gh attestation verify <file> -R kristoferlund/flycast-h700`
