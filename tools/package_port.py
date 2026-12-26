#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Packs smgalaxy.zip, the file players download.

  package_port.py <out.zip> --binary galaxy.aarch64 --shaders shaders-ready.bin
                  --converter galaxy-convert.aarch64.so

Everything else comes from this repository: packaging/port (launcher and
texts), the licence files and the converter.  The zip is the same byte for
byte whenever the files are.
"""
import argparse
import os
import sys
import zipfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'tools'))
import package_converter  # noqa: E402

LICENSES = {'LICENSE.txt': 'LICENSE', 'LICENSE-GalaxyQuest.txt': 'LICENSES/Unlicense-GalaxyQuest.txt',
            'LICENSE-Petari.txt': 'decomp/LICENSE-Petari.txt', 'NOTICE.txt': 'packaging/NOTICE.txt',
            'LICENSE-Zstandard.txt': 'tools/handheld/native/zstd/LICENSE',
            'LICENSE-LLVM.txt': 'LICENSES/LLVM-libcxx.txt'}
PROGRAMS = ('.sh', '.aarch64', 'galaxy-prepare')


def modules():
    """The Python files convert.py needs: cook.py and what it imports."""
    package_converter.ENTRY_POINTS = ['tools/cook/cook.py']
    return package_converter.needed_files()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('out')
    ap.add_argument('--binary', required=True)
    ap.add_argument('--shaders', required=True)
    ap.add_argument('--converter', required=True)
    args = ap.parse_args()
    files = {'smgalaxy/save/.keep': None, 'smgalaxy/galaxy.aarch64': args.binary, 'smgalaxy/shaders-ready.bin': args.shaders,
             'smgalaxy/convert/galaxy-convert.aarch64.so': args.converter,
             'smgalaxy/convert/convert.py': os.path.join(REPO, 'tools/handheld/convert.py')}
    port = os.path.join(REPO, 'packaging', 'port')
    for folder, _, names in os.walk(port):
        for name in names:
            path = os.path.join(folder, name)
            files[os.path.relpath(path, port).replace(os.sep, '/')] = path
    for name in modules():
        files['smgalaxy/convert/' + name[len('tools/'):]] = os.path.join(REPO, name)
    for name, path in LICENSES.items():
        files['smgalaxy/licenses/' + name] = os.path.join(REPO, path)
    with zipfile.ZipFile(args.out, 'w') as z:
        for name in sorted(files):
            info = zipfile.ZipInfo(name, date_time=(2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = (0o755 if name.endswith(PROGRAMS) else 0o644) << 16
            data = b''
            if files[name]:
                with open(files[name], 'rb') as fh:
                    data = fh.read()
            z.writestr(info, data)
    print('%s: %d bytes, %d files' % (args.out, os.path.getsize(args.out), len(files)))


if __name__ == '__main__':
    main()
