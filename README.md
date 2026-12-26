# GalaxyQuest Handheld

Super Mario Galaxy as a native program for small Linux handhelds, built from
[GalaxyQuest](https://github.com/bigmak94/GalaxyQuest) and the
[Petari](https://github.com/SMGCommunity/Petari) decompilation. Tested only on
the Anbernic RG SP (Allwinner H700) with Knulli.

**[Install on your handheld](#install-on-your-handheld)** | [Credits](CREDITS.md)

**You need your own copy of the game.** This repository contains no game data.
It is an unofficial fan project, not affiliated with or endorsed by Nintendo.

If you want the original handheld port, use
[Producdevity's](https://github.com/Producdevity/galaxy-linux-arm-port). For
the VR version, use [GalaxyQuest](https://github.com/bigmak94/GalaxyQuest).

Like GalaxyQuest itself, the port code here was written by AI. The handheld
part is by Claude, Anthropic's AI. Petari is the work of its own team. See
[CREDITS.md](CREDITS.md) for everyone this builds on.

## Install on your handheld

**[Download smgalaxy.zip](https://github.com/CartShelf/GalaxyQuest-Handheld/releases/latest/download/smgalaxy.zip)**

You need:

- a handheld with [PortMaster](https://portmaster.games/). Tested only on the
  Anbernic RG SP with Knulli; other devices may not work
- a dump of your own Super Mario Galaxy disc as an `.rvz` file. An `.iso` or
  `.wbfs` has to become an `.rvz` first: on a PC, open
  [Dolphin](https://dolphin-emu.org/), right-click the game, choose
  **Convert File** and pick the format RVZ. The handheld cannot read those two
  itself: they are encrypted with a key we may not include
- room on its SD card for that file and about 1.5 GB more. The `.rvz` can be
  deleted once the game starts

### 1. Copy everything to the SD card

1. Unzip `smgalaxy.zip` into the `ports` folder (on Knulli `roms/ports`, or
   `/userdata/roms/ports` over the network).
2. Copy your `.rvz` into `ports/smgalaxy/disc`. Any file name works. If it is
   already in the `wii` ROM folder, leave it there: it is found there too.

```
ports/
  Super Mario Galaxy (GalaxyQuest).sh
  smgalaxy/
    galaxy.aarch64
    disc/
      your game.rvz
```

The zip also puts `README.md`, `gameinfo.xml` and `port.json` next to the
`.sh` file. They do no harm, and you can delete them.

### 2. Convert it on the handheld

Start the game (see the next step for where it appears). The first start
converts your disc, which usually takes 7 to 15 minutes. Plug the
handheld in or start with a well charged battery. It happens only once. If it
is interrupted, start the game again and it goes on where it stopped.

What was tested: whole conversions on an Anbernic RG35XX SP with Knulli
(7 minutes, tested on the charger, 61.6 °C at the hottest), also after being
stopped halfway. All 2,366 files were the same as those made on a PC. The
`.rvz` for that was put together by our own tool from the files of a USA disc.
Not tested yet: an `.rvz` made by Dolphin, discs from other regions, and other
handhelds. If yours does not work, please open an
[issue](https://github.com/CartShelf/GalaxyQuest-Handheld/issues).

The movies are left out because they were not tested on a handheld; the game
skips them.

### 3. Start it

Update the game list or restart the device (in CartShelf: Start > Games &
Library > Rescan games). The game then appears under Ports as **Super Mario
Galaxy (GalaxyQuest)**; some menus leave out the part in brackets.

**The first start can take longer.** On an Anbernic RG SP, finished shaders
come with the download and the title screen is up after about half a minute.
Other devices build their own, which can take more than 10 minutes. You can play
meanwhile, but the save-file screen is slow and some objects appear late.
Later starts skip this.

### Converting on a PC instead

The way of the earlier versions still works, and needs no `.rvz`. You need a
Windows PC with about 16 GB free, and about 1.5 GB on the SD card.

1. Download `GalaxyQuest-Installer-windows-x86_64.exe` from
   [GalaxyQuest's latest release](https://github.com/bigmak94/GalaxyQuest/releases/latest) (tested with 0.1.12). No VR headset is
   needed.
2. Click into the address bar of the folder you saved it in, type `cmd` and
   press Enter.
3. Run this with your own paths. It takes `.iso`, `.rvz` and `.wbfs`. The
   output folder must not exist yet:

```bash
GalaxyQuest-Installer-windows-x86_64.exe --convert-only "C:\path\to\your\game.iso" "C:\path\to\converted" --without-movies
```

4. Copy the `files` and `sys` folders from `converted` into
   `ports/smgalaxy/data`.

On macOS or Linux, extract the disc with Dolphin and use
`GalaxyQuest-converter.zip` from the same release; its README explains how.

### Controls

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
| **Menu + Start** | **Quit** |

Sticks on devices that have them should work as on a Wii: the left one moves
Mario, the right one the pointer. Nobody has tested this yet.

### If something goes wrong

- **"No disc image found"**: there is no `.rvz` in `smgalaxy/disc`.
- **"cannot be converted on the handheld"**: the file is an `.iso` or `.wbfs`.
  Turn it into an `.rvz` with Dolphin first.
- **"already has a files folder"**: `smgalaxy/data` holds part of a game.
  Delete the `files` and `sys` folders in it and start again.
- **"Letting the device cool down"**: it goes on by itself.
- **The conversion fails**: open an issue with `convert.log` from
  `ports/smgalaxy`.
- **Slower when warm**: the game draws fewer pictures while the device is hot.
- Anything else: open an [issue](https://github.com/CartShelf/GalaxyQuest-Handheld/issues) with your device, its system and
  the files `log.txt` and `galaxy.log` from `ports/smgalaxy`.

Your saves are in `ports/smgalaxy/save`.

### Updating

Unzip the new `smgalaxy.zip` over the old one. Your `data` and `save` folders
stay as they are, and nothing is converted again.

**Please update from v0.1.0.** In a long session it could stop on a black
screen after many levels, and saving might have failed after that.

## What this version adds

- Fills a 3:2 screen, with buttons mapped to the labels printed on the device
- D-pad pointer for every menu and, with R2 held, anywhere
- Aims for 30 pictures a second: draws a smaller picture where a level is too
  heavy, and when the device gets warm first a smaller picture, then a lighter
  glow, and only then fewer pictures (28.6 to 29.4 on average in six heavy
  levels at normal clock speeds)
- Never changes clock speeds, and slows down by itself when the device gets hot
- Keeps memory use in check over long sessions

The handheld code is in `platform/sp/`. The rest of the changes are in the
commits after the first one, which is GalaxyQuest 0.1.12 as it was, without its
pictures and GitHub workflows.

## Build from source

Only needed if you want to change the program.

Needs clang and lld, CMake, Ninja, and an arm64 Linux sysroot with glibc 2.31
or older, SDL2, EGL, GLES and GCC 14's libstdc++. `SP_TOOLCHAIN` is a folder
with `llvm/` and `sysroot-arm64/` in it.

```bash
cmake -S . -B build-sp -G Ninja --toolchain cmake/sp-aarch64.cmake -DCMAKE_BUILD_TYPE=Release -DSP_TOOLCHAIN=/path/to/toolchain
ninja -C build-sp
```

The program is `build-sp/galaxy.aarch64`. A speed profile recorded on the
device (`-DGALAXY_PGO=<file>.profdata`) makes it a little faster.

The part that converts the disc on the handheld is in `tools/handheld/`:
`tools/handheld/native/build.sh` builds its native half, and
`tools/tests/test_handheld_convert.py` tests it with a made-up disc.
`tools/package_port.py` puts `smgalaxy.zip` together.

The Quest build files and the documents in `docs/` come from GalaxyQuest and
describe the VR version. They were not tested here.

## License

[GPL-3.0-or-later](LICENSE). Two files from GalaxyQuest contain code derived
from the [Dolphin Emulator](https://github.com/dolphin-emu/dolphin)
(GPL-2.0-or-later), so the program as a whole is GPL. The other parts keep
their own licenses: GalaxyQuest is [The Unlicense](LICENSES/Unlicense-GalaxyQuest.txt),
Petari is [CC0 1.0](decomp/LICENSE-Petari.txt), and the rest is listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

The source of each release is this repository at the release's tag.
