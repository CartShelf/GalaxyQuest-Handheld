#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Writes an RVZ image from an extracted game, to test the handheld converter.

  make_test_disc.py <folder with sys/fst.bin and files/> <out.rvz>
                    [--dol FILE | --embedded FOLDER] [--id RMGE01] [--no-movies]

Every file goes where fst.bin has it, in Zstandard blocks of 128 KB as
Dolphin writes them.  It is only good for this converter: there are no
partition keys or certificates in it, and no console or emulator starts it.

--embedded FOLDER makes a stand-in for main.dol out of the files in FOLDER
(the data the converter looks for in it).  Needs libzstd (libzstd.so.1).
"""
import argparse
import ctypes
import ctypes.util
import hashlib
import os
import struct

CHUNK, SECTOR, SECTOR_DATA = 0x20000, 0x8000, 0x7C00
GROUP_DATA = CHUNK // SECTOR * SECTOR_DATA
PARTITION, DATA = 0x50000, 0x70000

_zstd = ctypes.CDLL(ctypes.util.find_library('zstd') or 'libzstd.so.1')
_zstd.ZSTD_compressBound.restype = _zstd.ZSTD_compress.restype = ctypes.c_size_t
_zstd.ZSTD_compressBound.argtypes = [ctypes.c_size_t]
_zstd.ZSTD_compress.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_int]


def compress(data):
    out = ctypes.create_string_buffer(_zstd.ZSTD_compressBound(len(data)))
    size = _zstd.ZSTD_compress(out, len(out), data, len(data), 5)
    if size > len(out):
        raise RuntimeError('ZSTD_compress failed')
    return out.raw[:size]


def fst_files(fst):
    """(path, offset, size) of every file in a Wii file table."""
    count = struct.unpack_from('>I', fst, 8)[0]
    out, folders = [], [('', count)]
    for i in range(1, count):
        while folders[-1][1] <= i:
            folders.pop()
        word, a, b = struct.unpack_from('>III', fst, 12 * i)
        start = 12 * count + (word & 0xFFFFFF)
        path = folders[-1][0] + fst[start:fst.index(b'\0', start)].decode('shift_jis')
        if word >> 24:
            folders.append((path + '/', b))
        else:
            out.append((path, a << 2, b))
    return out


def stand_in_dol(folder):
    body = b''
    for name in sorted(os.listdir(folder)):
        with open(os.path.join(folder, name), 'rb') as fh:
            body += fh.read()
        body += bytes(-len(body) % 32 + 32)
    head = bytearray(0x100)
    struct.pack_into('>I', head, 0x1C, 0x100)       # first data section: offset, address, size
    struct.pack_into('>I', head, 0x64, 0x80400000)
    struct.pack_into('>I', head, 0xAC, len(body))
    return bytes(head) + body


class Pieces:
    """The partition's data as (offset, size, bytes or path), read in order."""

    def __init__(self, pieces):
        self.pieces = sorted((p for p in pieces if p[1]), key=lambda p: p[0])
        self.size = max(p[0] + p[1] for p in self.pieces)
        self.at, self.name, self.fh = 0, None, None

    def read(self, offset, size):
        while self.at < len(self.pieces) and sum(self.pieces[self.at][:2]) <= offset:
            self.at += 1
        out, i = None, self.at
        while i < len(self.pieces) and self.pieces[i][0] < offset + size:
            start, length, source = self.pieces[i]
            begin, end = max(start, offset), min(start + length, offset + size)
            if isinstance(source, bytes):
                data = source[begin - start:end - start]
            else:
                if self.name != source:
                    if self.fh:
                        self.fh.close()
                    self.name, self.fh = source, open(source, 'rb')
                self.fh.seek(begin - start)
                data = self.fh.read(end - begin)
            if len(data) != end - begin:
                raise RuntimeError('%s is shorter than fst.bin says' % source)
            out = out or bytearray(size)
            out[begin - offset:end - offset] = data
            i += 1
        return out


def make(folder, out_path, dol, disc_id='RMGE01', movies=True):
    with open(os.path.join(folder, 'sys', 'fst.bin'), 'rb') as fh:
        fst = fh.read()
    fst += bytes(-len(fst) % 4)
    pieces = []
    for path, offset, size in fst_files(fst):
        if movies or not path.startswith('MovieData/'):
            pieces.append((offset, size, os.path.join(folder, 'files', path)))
    end = max(p[0] + p[1] for p in pieces)
    fst_at = (end + 0xFFFF) & ~0xFFFF
    dol_at = (fst_at + len(fst) + 0xFFF) & ~0xFFF
    boot = bytearray(0x440)
    boot[:6] = disc_id.encode()
    struct.pack_into('>I', boot, 0x18, 0x5D1C9EA3)
    struct.pack_into('>III', boot, 0x420, dol_at >> 2, fst_at >> 2, len(fst) >> 2)
    data = Pieces(pieces + [(0, len(boot), bytes(boot)), (fst_at, len(fst), fst), (dol_at, len(dol), dol)])
    sectors = -(-data.size // SECTOR_DATA)

    raw = bytearray(DATA)  # the disc outside the partition's data: header, partition table, partition header
    raw[:0x20] = boot[:0x20]
    struct.pack_into('>II', raw, 0x40000, 1, 0x40020 >> 2)
    struct.pack_into('>II', raw, 0x40020, PARTITION >> 2, 0)
    struct.pack_into('>I', raw, PARTITION + 0x2B8, (DATA - PARTITION) >> 2)
    disc_size = DATA + sectors * SECTOR

    groups = []
    with open(out_path, 'wb') as out:
        out.write(bytes(0x48 + 0xDC))

        def group(data, lists):
            if data is None:
                groups.append((0, 0, 0))
                return
            out.write(bytes(-out.tell() % 4))
            stored = compress(lists + bytes(data))
            groups.append((out.tell() // 4, len(stored) | 0x80000000, 0))
            out.write(stored)

        for at in range(0, len(raw), CHUNK):
            group(raw[at:at + CHUNK], b'')
        raw_groups = len(groups)
        for at in range(0, sectors * SECTOR_DATA, GROUP_DATA):
            size = min(GROUP_DATA, sectors * SECTOR_DATA - at)
            group(data.read(at, size), b'\0\0')

        def table(blob):
            out.write(bytes(-out.tell() % 4))
            at = out.tell()
            out.write(blob)
            return at, len(blob)

        raw_table = table(compress(struct.pack('>QQII', 0x80, DATA - 0x80, 0, raw_groups)))
        group_table = table(compress(b''.join(struct.pack('>III', *g) for g in groups)))
        parts = bytes(16) + struct.pack('>8I', DATA // SECTOR, sectors, raw_groups, len(groups) - raw_groups,
                                        DATA // SECTOR + sectors, 0, len(groups), 0)
        parts_at = table(parts)[0]
        disc = struct.pack('>IIiI', 2, 5, 5, CHUNK) + bytes(raw[:0x80])
        disc += struct.pack('>IIQ', 1, 0x30, parts_at) + hashlib.sha1(parts).digest()
        disc += struct.pack('>IQI', 1, *raw_table) + struct.pack('>IQI', len(groups), *group_table)
        disc += bytes(0xDC - len(disc))
        head = b'RVZ\x01' + struct.pack('>III', 0x01000000, 0x00030000, 0xDC) + hashlib.sha1(disc).digest()
        head += struct.pack('>QQ', disc_size, out.tell())
        if data.fh:
            data.fh.close()
        out.seek(0)
        out.write(head + hashlib.sha1(head).digest() + disc)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('folder')
    ap.add_argument('out')
    ap.add_argument('--dol')
    ap.add_argument('--embedded')
    ap.add_argument('--id', default='RMGE01')
    ap.add_argument('--no-movies', action='store_true')
    args = ap.parse_args()
    if args.dol:
        with open(args.dol, 'rb') as fh:
            dol = fh.read()
    elif args.embedded:
        dol = stand_in_dol(args.embedded)
    else:
        ap.error('--dol or --embedded is needed')
    make(args.folder, args.out, dol, args.id, not args.no_movies)
    print('%s: %d bytes' % (args.out, os.path.getsize(args.out)))


if __name__ == '__main__':
    main()
