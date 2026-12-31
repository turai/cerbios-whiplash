#!/usr/bin/env bash
# package.sh <parts> <out>: the build jobs' artifacts -> the zips users get:
#   cerbios-whiplash-xbox.zip          what goes onto the console
#   cerbios-whiplash-modxo-picow.zip  Modxo with Bluetooth pads, for the Pico W
#   cerbios-whiplash-<platform>.zip    packer, module.sys, xvblade, xvbx, dualpart
set -euo pipefail
cd "$(dirname "$0")/../.."
P=$1 O=$2
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
mkdir -p "$O"; O=$(cd "$O" && pwd)
common() { cp LICENSE EXCEPTION docs/install.md "$1/"; cp "$P/part-xbox/BUILD-INFO.txt" "$1/"; }

d=$W/cerbios-whiplash-xbox
mkdir "$d"; common "$d"
cp -r "$P"/part-xbox/{plugins,overlay,netbrowse,LICENSE-opus.txt} "$d/"
(cd "$W" && zip -qr "$O/${d##*/}.zip" "${d##*/}")

d=$W/cerbios-whiplash-modxo-picow
mkdir "$d"
cp "$P"/part-modxo/* docs/install.md "$d/"
cp modxo/README.md "$d/README-modxo.md"
(cd "$W" && zip -qr "$O/${d##*/}.zip" "${d##*/}")

for p in linux-x64 linux-arm64 macos-arm64 windows-x64 windows-arm64; do
  d=$W/cerbios-whiplash-$p
  mkdir "$d"; common "$d"
  cp "$P/part-packer/$p"/* "$P/part-xvblade-${p%%-*}/$p"/* "$P/part-xbox/module.sys" "$d/"
  # artifacts lose the execute bit; zip keeps it
  for b in packer xvblade xvbx dualpart; do
    if [ "${p%%-*}" = windows ]; then test -s "$d/$b.exe"; else chmod +x "$d/$b"; fi
  done
  (cd "$W" && zip -qr "$O/${d##*/}.zip" "${d##*/}")
done
ls -l "$O"
