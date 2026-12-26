Dreamcast libretro core for handhelds with the Allwinner H700 (64-bit ARM Linux, glibc 2.41 or newer, OpenGL ES 3).

- `flycast-h700-*-aarch64.tar.gz`: the core, `flycast_libretro.so`, ready to use
- `flycast-h700-*-source.tar.gz`: the complete source of that core

A frontend that runs one frame per display refresh must set the core option `reicast_vblank_pacing` to `enabled`.
What changed and how fast it is: [README](https://github.com/kristoferlund/flycast-h700/blob/h700/tools/h700/README.md)
