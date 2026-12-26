#!/bin/bash
# Builds galaxy-convert.so.  build.sh <output file> [target]
#   for a handheld:     build.sh out/galaxy-convert.aarch64.so aarch64-linux-gnu.2.28
#   for this computer:  build.sh out/galaxy-convert.so
# Uses zig as the cross compiler (pip install ziglang==0.17.1); ZIG names another one.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=$1; target=${2:-native}
zig=${ZIG:-python3 -m ziglang}
[ -n "$out" ] || { echo "usage: $0 <output file> [target]" >&2; exit 2; }
mkdir -p "$(dirname "$out")"
cpu=(); case $target in aarch64*) cpu=(-mcpu=cortex_a53-crypto) ;; esac
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
flags=(-target "$target" "${cpu[@]}" -O2 -ffp-contract=off -fPIC -fno-sanitize=undefined -fvisibility=hidden -D_FILE_OFFSET_BITS=64)
$zig cc "${flags[@]}" -DZSTD_DISABLE_ASM=1 -c "$here/zstd/zstddeclib.c" -o "$tmp/zstd.o"
$zig c++ "${flags[@]}" -std=c++17 -I"$here/starlet/include" -I"$here/zstd" -shared -s \
  "$here/convert_native.cpp" "$here"/starlet/src/disc/*.cpp "$tmp/zstd.o" -o "$out"
