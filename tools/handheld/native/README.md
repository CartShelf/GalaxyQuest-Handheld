# The converter's native part

`build.sh` makes `galaxy-convert.so`, which `tools/handheld/convert.py` loads.

| Folder | From | License |
|--|--|--|
| `starlet/` | [Starlet](https://github.com/Producdevity/starlet) by Producdevity, commit 1fc7c669578d, unchanged: the RVZ and WIA reader | GPL-3.0 |
| `zstd/` | [Zstandard](https://github.com/facebook/zstd), commit 794ea1b0afca: `zstddeclib.c` is its own single-file decoder (`build/single_file_libs`) | BSD-3-Clause |
| `convert_native.cpp` | this repository | GPL-3.0-or-later |
