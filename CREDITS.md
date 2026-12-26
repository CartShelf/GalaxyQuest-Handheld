# Credits

This version exists because other people published their work. Thank you!

## What it is built from

- **[GalaxyQuest](https://github.com/bigmak94/GalaxyQuest)** by bigmak94 and
  the GalaxyQuest project (The Unlicense): the native port this version
  starts from. Its graphics, sound, system and save code, and the disc
  converter, do most of the work here.
- **[Petari](https://github.com/SMGCommunity/Petari)** by the SMGCommunity
  (CC0 1.0): the decompilation of Super Mario Galaxy, which is the game code
  itself.

## Whose ideas it uses

- **[Producdevity](https://github.com/Producdevity)**, author of the original
  handheld port,
  [galaxy-linux-arm-port](https://github.com/Producdevity/galaxy-linux-arm-port),
  and of [Starlet](https://github.com/Producdevity/starlet), the library under
  it (both GPL-3.0). Reading that source gave this version several ideas:
  keeping drawing settings in uniforms, skipping the divide for each texture
  sample, blurring the glow in small passes, drawing meshes in visible pieces,
  leaving out work for models that are not drawn, and steering the ray and
  star ball with the D-pad. They were written anew for this code base, and
  no code was copied. Jumping straight to levels and replaying recorded
  button presses for tests also follows Producdevity's advice. The
  handheld's converter reads disc images with Starlet's own disc reader
  (GPL-3.0), unchanged.
- **[Dolphin Emulator](https://github.com/dolphin-emu/dolphin)** by the
  Dolphin Emulator Project (GPL-2.0 or later): GalaxyQuest's renderer and
  sound mixer follow its documentation of the Wii's graphics and sound
  hardware, and two pieces of their code come from Dolphin: the TEV compare
  expressions in `platform/src/gx/gl_shadergen.cpp` and the pattern set-up in
  `platform/src/audio/dsp_mixer.cpp`. Because of them this repository is
  GPL-3.0-or-later: see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
  GalaxyQuest's converter also uses DolphinTool, a separate program, to read
  discs.

## Also in this repository

These come with GalaxyQuest and Petari. Their license texts are in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and beside the code. The
handheld program does not contain them.

- AMD FidelityFX CAS (MIT), the Inter font (SIL OFL 1.1) and the Android
  native app glue (Apache 2.0), used by the VR version; its build also
  downloads the Khronos OpenXR loader (Apache 2.0)
- The Bluetooth library in Petari, which contains code from Android's
  bluedroid: see [its NOTICE](decomp/src/RVL_SDK/bte/NOTICE)

## What the handheld program uses

- Dolphin's code in the two files above (GPL-2.0 or later)
- SDL2 (zlib license), from the device
- libstdc++ and libgcc from GCC 14 (GPL-3.0 or later with the GCC Runtime
  Library Exception), linked in

The handheld code was written by Claude, Anthropic's AI, for CartShelf.
If someone is missing here, please open an issue.
