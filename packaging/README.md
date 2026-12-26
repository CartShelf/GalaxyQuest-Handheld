# Licence files for smgalaxy.zip

Every `smgalaxy.zip` carries these in `smgalaxy/licenses/`:

| In the zip | From |
|--|--|
| `LICENSE.txt` | [LICENSE](../LICENSE) (GPL-3.0) |
| `LICENSE-GalaxyQuest.txt` | [LICENSES/Unlicense-GalaxyQuest.txt](../LICENSES/Unlicense-GalaxyQuest.txt) |
| `LICENSE-Petari.txt` | [decomp/LICENSE-Petari.txt](../decomp/LICENSE-Petari.txt) |
| `LICENSE-Zstandard.txt` | [zstd/LICENSE](../tools/handheld/native/zstd/LICENSE) |
| `LICENSE-LLVM.txt` | [LLVM-libcxx.txt](../LICENSES/LLVM-libcxx.txt) |
| `NOTICE.txt` | [NOTICE.txt](NOTICE.txt) |

Build each release's `galaxy.aarch64` from the commit its tag points to, so
the published source is the program's source.

The launcher and the texts of the zip are in [port](port). `tools/package_port.py`
puts it all together.
