Dreamcast libretro core for 64-bit Linux with glibc 2.38 or newer.

- `flycast-libretro-*-x86_64.tar.gz`: for PCs, with OpenGL
- `flycast-libretro-*-aarch64.tar.gz`: for handhelds with the Allwinner H700, with OpenGL ES 3
- `flycast-libretro-*-source.tar.gz`: the complete source of both

A frontend that runs one frame per display refresh must set the core option `reicast_vblank_pacing` to `enabled`.
What changed and how fast it is: [README](https://github.com/kristoferlund/flycast-h700#readme)
