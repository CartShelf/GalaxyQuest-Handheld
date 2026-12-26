## Notes

Thanks to:

- bigmak94 and the GalaxyQuest project for [GalaxyQuest](https://github.com/bigmak94/GalaxyQuest), the native port this version is built from
- the SMGCommunity for [Petari](https://github.com/SMGCommunity/Petari), the decompilation of Super Mario Galaxy
- [Producdevity](https://github.com/Producdevity), author of the original handheld port, [galaxy-linux-arm-port](https://github.com/Producdevity/galaxy-linux-arm-port), and of [Starlet](https://github.com/Producdevity/starlet). Several speed and control ideas came from reading that source. The game has no code from there; the converter reads the `.rvz` with Starlet's disc reader (GPL-3.0).
- the [Dolphin Emulator](https://github.com/dolphin-emu/dolphin) project, whose documentation of the Wii's hardware GalaxyQuest follows, whose code is in two pieces of its graphics and sound (GPL-2.0 or later), and whose DolphinTool its converter uses

The handheld code was written by Claude, Anthropic's AI. The full list is in [CREDITS.md](https://github.com/CartShelf/GalaxyQuest-Handheld/blob/main/CREDITS.md).

The program is licensed under the GNU GPL, version 3 or later: see `smgalaxy/licenses`.

This is an unofficial fan project, not affiliated with or endorsed by Nintendo. It contains no game data.

You need your own Super Mario Galaxy disc, dumped to an `.rvz` file. Put it in `ports/smgalaxy/disc` and start the game: the first start converts it on the handheld (usually 7 to 15 minutes). It needs about 1.5 GB free on the SD card besides the `.rvz`, which you can delete afterwards. An `.iso` or `.wbfs` has to become an `.rvz` first: in Dolphin on a PC, right-click the game and choose Convert File.

Finished shaders for the Anbernic RG SP are included. Other devices build their own at the first start, which can take more than 10 minutes. You can play meanwhile, but the save-file screen is slow and a few objects can appear late. Later starts skip this. The game draws fewer pictures for a while when the device gets warm. It does not change clock speeds.

The movies are left out because they were not tested on a handheld; the game skips them. Step by step: [github.com/CartShelf/GalaxyQuest-Handheld](https://github.com/CartShelf/GalaxyQuest-Handheld#install-on-your-handheld)

## Controls

Button names are the labels on an Anbernic RG SP.

| Button | Action |
|--|--|
| D-Pad | Move Mario. In menus, step from button to button; on the save files, galaxy map and level list, move the pointer |
| A | Jump, confirm |
| A or B (tap) | Skip through text boxes |
| B | Crouch, ground pound; back in menus |
| X | Spin |
| Y | C button |
| L1 | Shoot star bits |
| R1 (hold) + A, B, X, Y | Move the pointer while the D-Pad still moves Mario |
| R2 (hold) + D-Pad | Move the pointer |
| L2 (hold) + D-Pad | Turn the camera |
| Start | Plus button |
| Select | Minus button |
| Menu + Start | Quit |

## Compile

Source: [github.com/CartShelf/GalaxyQuest-Handheld](https://github.com/CartShelf/GalaxyQuest-Handheld)

Needs clang and lld, CMake, Ninja, and an arm64 Linux sysroot with glibc 2.31 or older, SDL2, EGL, GLES and GCC 14's libstdc++. `SP_TOOLCHAIN` is a folder with `llvm/` and `sysroot-arm64/` in it.

```bash
cmake -S . -B build-sp -G Ninja --toolchain cmake/sp-aarch64.cmake -DCMAKE_BUILD_TYPE=Release -DSP_TOOLCHAIN=/path/to/toolchain
ninja -C build-sp
```

The program is `build-sp/galaxy.aarch64`. The released file was also built with a speed profile recorded on the device (`-DGALAXY_PGO=<file>.profdata`), so a build without one plays the same but runs a little slower.
