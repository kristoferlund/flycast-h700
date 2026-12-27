> [!NOTE]
> **This is a fork of [Flycast](https://github.com/flyinghead/flycast), made faster for Allwinner H700 handhelds** (Anbernic RG35XX and
> RG40XX families: four Cortex-A53 cores at 1.4 GHz and a Mali-G31). It also runs on ordinary 64-bit PCs. The work is in the `h700` branch and is based on upstream commit `b515623`.
> It is not an official Flycast build, so please do not report problems with it to the Flycast project.

## What this fork changes

Speed on an Anbernic RG40XX V in Sonic Adventure, where 100% is the speed of a real Dreamcast:

| Scene | Flycast | This fork |
|---|---|---|
| Station Square at night, the heaviest scene found | 59% | **133%** |
| Second scene | 98% | **267%** |

Other games, in one gameplay scene each unless noted:

| Game | This fork, version 1.1 | This branch |
|---|---|---|
| Sega Rally 2 (Windows CE), two race scenes | 32% | **124% and 132%** |
| Tony Hawk's Pro Skater 2 | 40% | **121%** |
| Test Drive Le Mans, 20 cars | 113% | **116%** |
| NBA 2K1, match | 41% | 41%, too slow to play |

There is no frame skipping, lower resolution or changed clock speed. In a 3,000-frame comparison with threaded rendering off, picture and
sound were the same as upstream at every checkpoint. The other games, with Street Fighter III and Soulcalibur, had the same picture and sound as version 1.1
in shorter comparisons, except for the sound timing of Sega Rally 2: see the next table.

| Change | Helps on |
|---|---|
| **Faster recompiled code:** direct memory access with one instruction, inline vector operations, shorter block entries and exits, cycle counter in a register | 64-bit ARM |
| **Instruction scheduling** for processors that run instructions in order | 64-bit ARM, mostly Cortex-A53, A55 and A35 |
| **Idle loops skipped** up to the next event, with exact timing | 64-bit ARM |
| **Full 4 GB address space mapped**, and fewer checks for code that changes itself | 64-bit ARM Linux, not Android |
| **Windows CE games:** the host's memory hardware translates the addresses of the game, blocks of code are linked, and the sound hardware runs on another core. Its interrupt can be up to 1.5 ms late, always by the same time | 64-bit ARM Linux with 4 KB pages |
| **Render to texture:** only the part that the game uses is copied back | Any device with OpenGL, in games that need this copy |
| **Faster sound:** cheaper code for the DSP and the ARM7 | 64-bit ARM |
| **More threads:** the sound DSP and the display list parser run on other cores | Any processor with several cores; the parser needs the OpenGL renderer |
| **Less work for the graphics driver:** smaller vertices and indices, no waiting for the GPU when buffers are updated | OpenGL 3 and OpenGL ES 3, found on the Mali-G31 with Panfrost |
| **Fewer draw calls:** translucent triangles with the same state are drawn together when the picture can't change | Any device, with per-triangle sorting |
| **Cheaper scheduler and sound mixer** | Any device |
| **Reliability:** fixes for hangs and crashes when a game stops, and memory cards saved at once | Any device |

Nothing checks for an H700, so other devices use the same optimizations where the table says so.

**On a PC** (x86_64 Linux), the gain is mostly reliability: in the player of Romakase, the Flycast package of Arch Linux hung when a game
stopped, and this fork did not. Picture and sound were the same as with that package at all 60 checkpoints of a 1,500-frame run. This was
tested on emulated PC hardware, not yet on a real PC. Windows, macOS, Android and the other platforms of Flycast have not been built or
tested with these changes.

**Download:** the ready-made libretro cores for PCs and H700 handhelds are in the [releases](https://github.com/kristoferlund/flycast-h700/releases). To add it to Romakase, see
[packaging/h700/ROMAKASE.md](packaging/h700/ROMAKASE.md).

Measurements, settings for frontends and test tools: [tools/h700/README.md](tools/h700/README.md).

---

# Flycast

[![Android CI](https://github.com/flyinghead/flycast/actions/workflows/android.yml/badge.svg)](https://github.com/flyinghead/flycast/actions/workflows/android.yml)
[![C/C++ CI](https://github.com/flyinghead/flycast/actions/workflows/c-cpp.yml/badge.svg)](https://github.com/flyinghead/flycast/actions/workflows/c-cpp.yml)
[![Nintendo Switch CI](https://github.com/flyinghead/flycast/actions/workflows/switch.yml/badge.svg)](https://github.com/flyinghead/flycast/actions/workflows/switch.yml)
[![Windows UWP CI](https://github.com/flyinghead/flycast/actions/workflows/uwp.yml/badge.svg)](https://github.com/flyinghead/flycast/actions/workflows/uwp.yml)
[![BSD CI](https://github.com/flyinghead/flycast/actions/workflows/bsd.yml/badge.svg)](https://github.com/flyinghead/flycast/actions/workflows/bsd.yml)

<img src="shell/linux/flycast.png" alt="flycast logo" width="150"/>

[**Flycast**](https://www.flyca.st) is a multi-platform Sega Dreamcast, Naomi, Naomi 2, and Atomiswave emulator derived from [**reicast**](https://github.com/skmp/reicast-emulator).

You can find some basic information on our [**website**](https://www.flyca.st). Details about configuration and supported features can be found on [**TheArcadeStriker's flycast wiki**](https://github.com/TheArcadeStriker/flycast-wiki/wiki).

Join us on our [**Discord server**](https://discord.gg/X8YWP8w) for a chat.

## Downloads ![android](https://flyinghead.github.io/flycast-builds/android.jpg) ![windows](https://flyinghead.github.io/flycast-builds/windows.png) ![linux](https://flyinghead.github.io/flycast-builds/ubuntu.png) ![apple](https://flyinghead.github.io/flycast-builds/apple.png) ![switch](https://flyinghead.github.io/flycast-builds/switch.png) ![xbox](https://flyinghead.github.io/flycast-builds/xbox.png)

Get builds for your system from the [**builds page**](https://flyinghead.github.io/flycast-builds/) or [**GitHub Releases**](https://github.com/flyinghead/flycast/releases).

- **Latest master builds:** regular builds from the `master` branch with recent fixes and updates.
- **Nightly dev builds:** experimental builds with the latest features and changes.
- **Stable tagged releases:** versioned release builds published on GitHub Releases.

Automated test results are available from the builds page as well.

## Install

### Android ![android](https://flyinghead.github.io/flycast-builds/android.jpg)

&emsp;Install Flycast from [**Google Play**](https://play.google.com/store/apps/details?id=com.flycast.emulator).

### Flatpak (Linux ![ubuntu logo](https://flyinghead.github.io/flycast-builds/ubuntu.png))

1. [Set up Flatpak](https://www.flatpak.org/setup/).

2. Install Flycast from [Flathub](https://flathub.org/apps/details/org.flycast.Flycast):

&emsp;`flatpak install -y org.flycast.Flycast`

3. Run Flycast:

&emsp;`flatpak run org.flycast.Flycast`

### Homebrew (macOS ![apple logo](https://flyinghead.github.io/flycast-builds/apple.png))

1. [Set up Homebrew](https://brew.sh) or run `brew update` if already installed.

2. Choose one channel:

| Channel              | Install command                                         |
| -------------------- | ------------------------------------------------------- |
| Master (recommended) | `brew install --cask flyinghead/flycast/flycast@master` |
| Stable               | `brew install --cask flyinghead/flycast/flycast`        |
| Nightly dev          | `brew install --cask flyinghead/flycast/flycast@dev`    |

3. Run Flycast from your Application folder

&emsp;See the <a href="https://github.com/flyinghead/homebrew-flycast#readme">Flycast tap</a> for updating, uninstalling, and switching channels.

### iOS

&emsp;Due to persistent harassment from an iOS user, support for this platform has been dropped.

### Xbox One/Series ![xbox logo](https://flyinghead.github.io/flycast-builds/xbox.png)

&emsp;Grab the latest build from [**the builds page**](https://flyinghead.github.io/flycast-builds/), or the [**GitHub Actions**](https://github.com/flyinghead/flycast/actions/workflows/uwp.yml). Then install it using the **Xbox Device Portal**.

## Build from source

### macOS

&emsp;Right-click the bootstrap script and choose **Open**:

&emsp;`shell/apple/generate_xcode_project.command`

### Windows

&emsp;Double-click the bootstrap script:

&emsp;`shell\windows\generate_vs_project.bat`

### Linux

#### Dependencies

- **C/C++ compiler toolchain** (e.g. `gcc`/`g++`)
- **CMake**
- **make**
- **libcurl** (development headers)
- **libudev** (development headers)
- **SDL2** (development headers)
- **Graphics API**: Vulkan, OpenGL

#### Build

```
$ git clone --recursive https://github.com/flyinghead/flycast.git
$ cd flycast
$ mkdir build && cd build
$ cmake ..
$ make
```

## Packaging status

[![Packaging status](https://repology.org/badge/vertical-allrepos/flycast.svg)](https://repology.org/project/flycast/versions)
