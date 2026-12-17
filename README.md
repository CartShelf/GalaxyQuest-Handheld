# GalaxyQuest Handheld

Super Mario Galaxy as a native program for small Linux handhelds, built from
[GalaxyQuest](https://github.com/bigmak94/GalaxyQuest) and the
[Petari](https://github.com/SMGCommunity/Petari) decompilation. Tested only on
the Anbernic RG SP (Allwinner H700) with Knulli.

**You need your own copy of the game.** This repository contains no game data.
It is an unofficial fan project, not affiliated with or endorsed by Nintendo.

If you want the original handheld port, use
[Producdevity's](https://github.com/Producdevity/galaxy-linux-arm-port). For
the VR version, use [GalaxyQuest](https://github.com/bigmak94/GalaxyQuest).

Like GalaxyQuest itself, the port code here was written by AI. The handheld
part is by Claude, Anthropic's AI. Petari is the work of its own team. See
[CREDITS.md](CREDITS.md) for everyone this builds on.

## What this version adds

- Fills a 3:2 screen, with buttons mapped to the labels printed on the device
- D-pad pointer for the save files, the galaxy map and, with R2 held, anywhere
- Draws a smaller picture where a level is too heavy, to stay near 30 pictures
  a second
- Never changes clock speeds, and slows down by itself when the device gets hot
- Keeps memory use in check over long sessions

The handheld code is in `platform/sp/`. The rest of the changes are in the
second commit; the first one is GalaxyQuest 0.1.12 as it was, without its
pictures and GitHub workflows.

## Game data

Dump your own disc and convert it on a PC with GalaxyQuest's converter
(tested with 0.1.12):

```bash
GalaxyQuest-Installer --convert-only "/path/to/your/dump" "/path/to/new/folder"
```

## Build

Needs clang and lld, CMake, Ninja, and an arm64 Linux sysroot with glibc 2.31
or older, SDL2, EGL, GLES and GCC 14's libstdc++. `SP_TOOLCHAIN` is a folder
with `llvm/` and `sysroot-arm64/` in it.

```bash
cmake -S . -B build-sp -G Ninja --toolchain cmake/sp-aarch64.cmake -DCMAKE_BUILD_TYPE=Release -DSP_TOOLCHAIN=/path/to/toolchain
ninja -C build-sp
```

The program is `build-sp/galaxy.aarch64`. A speed profile recorded on the
device (`-DGALAXY_PGO=<file>.profdata`) makes it a little faster.

The Quest build files and the documents in `docs/` come from GalaxyQuest and
describe the VR version. They were not tested here.

## License

[The Unlicense](LICENSE), like GalaxyQuest. Petari is CC0 1.0. Other parts keep
their own licenses: see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
