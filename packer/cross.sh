#!/usr/bin/env bash
# Build the packer for every platform we release, with zig (ZIG="zig" or
# "python3 -m ziglang"): cross.sh <outdir> -> <outdir>/<platform>/packer[.exe]
# The Linux ones are static.
set -euo pipefail
OUT=$(mkdir -p "$1" && cd "$1" && pwd) # relative to the caller
cd "$(dirname "$0")"
read -ra zig <<< "${ZIG:-zig}"
make ../module/build/modload.bin
build() { # platform, zig target, file name
  mkdir -p "$OUT/$1"
  "${zig[@]}" cc -target "$2" -std=c23 -O2 -s -Wall -Wextra -Wno-c23-extensions -Wno-int-to-pointer-cast -o "$OUT/$1/$3" \
    main.c bios.c cerbios.c module.c lzx.c lzx_encode.c crypto.c bytes.c
  echo "built $OUT/$1/$3"
}
build linux-x64     x86_64-linux-musl   packer
build linux-arm64   aarch64-linux-musl  packer
build macos-arm64   aarch64-macos       packer
build windows-x64   x86_64-windows-gnu  packer.exe
build windows-arm64 aarch64-windows-gnu packer.exe
