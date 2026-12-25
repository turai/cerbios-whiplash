#!/usr/bin/env bash
# Modxo with our patches: pinned Team Resurgent revision + patches/*.patch.
#   ./build.sh [pinout]   build (default official_picow) -> build/out/modxo_<pinout>.uf2
#   ./build.sh export     turn commits made in build/src since the pin into patches/
# Patches are applied with git am, so edit in build/src, commit there, then export.
set -euo pipefail
cd "$(dirname "$0")"
UPSTREAM=https://github.com/Team-Resurgent/Modxo.git
PIN=edb0843078bc7e6842bcbd8bfcfb66ef763aa5c1   # "Fix SERIRQ r3mux check"
SRC=build/src
REF=${MODXO_REF:-$HOME/Development/Modxo}   # local clone used as object cache, optional

if [ "${1:-}" = export ]; then
  rm -f patches/*.patch
  git -C $SRC format-patch -q --no-signature --zero-commit -N "$PIN..HEAD" -o "$PWD/patches"
  # the author as in this repo, not whatever address build/src's commits carry
  me="$(git config user.name) <$(git config user.email)>"
  sed -i "1,5s/^From: .*/From: $me/" patches/*.patch
  ls patches; exit 0
fi
PINOUT=${1:-official_picow}

if [ ! -d $SRC/.git ]; then
  mkdir -p build
  ref=(); [ -d "$REF/.git" ] && ref=(--reference-if-able "$REF")
  git clone -q "${ref[@]}" $UPSTREAM $SRC
  git -C $SRC checkout -q -B whiplash $PIN
  sdkref=(); [ -d "$REF/external/pico-sdk/.git" ] && sdkref=(--reference "$REF/external/pico-sdk")
  git -C $SRC submodule update -q --init "${sdkref[@]}" external/pico-sdk
  git -C $SRC/external/pico-sdk submodule update -q --init lib/btstack lib/cyw43-driver lib/tinyusb lib/lwip
  for p in patches/*.patch; do [ -e "$p" ] || continue
    git -C $SRC -c user.name=whiplash -c user.email=whiplash@localhost am -q "$PWD/$p"; done
fi
# The pico-sdk's BTstack gets patches/btstack/*.patch as working-tree edits (it is a
# submodule: kept as plain diffs, made with git diff there), each once.
BTSTACK=$SRC/external/pico-sdk/lib/btstack
for p in patches/btstack/*.patch; do [ -e "$p" ] || continue
  git -C $BTSTACK apply --reverse --check "$PWD/$p" 2>/dev/null || git -C $BTSTACK apply "$PWD/$p"; done
# Warn when build/src's commits and patches/ disagree (uncommitted edits are fine for dev).
if [ -n "$(ls patches/*.patch 2>/dev/null)" ]; then
  n=$(ls patches/*.patch | wc -l); c=$(git -C $SRC rev-list --count "$PIN..HEAD")
  [ "$n" = "$c" ] || echo "warning: build/src has $c commits on the pin, patches/ has $n (run ./build.sh export?)"
fi

B=build/$PINOUT
nix shell nixpkgs#gcc nixpkgs#cmake nixpkgs#ninja nixpkgs#gcc-arm-embedded nixpkgs#python3 -c bash -c "
  set -e
  cmake -S $SRC -B $B -G Ninja -DMODXO_PINOUT=$PINOUT -DCMAKE_BUILD_TYPE=Release >/dev/null
  ninja -C $B"
mkdir -p build/out
O=build/out
cp $B/modxo_$PINOUT.uf2 $O/modxo_$PINOUT.uf2   # everything: Modxo and (btpad boards) the radio firmware
# modxo_<pinout>.bin: Modxo's bank only (0x000000), for the PrometheOS packer (modxo-custom.bin).
# The SDK's own .bin is not: it runs to the radio firmware at 0x1C0000 with zeros in between.
nix shell nixpkgs#gcc-arm-embedded -c arm-none-eabi-objcopy -O binary -R .btpad_fw $B/modxo_$PINOUT.elf $O/modxo_$PINOUT.bin
[ "$(stat -c %s $O/modxo_$PINOUT.bin)" -le $((0x3E000)) ] || { echo "error: Modxo runs into its settings sector"; exit 1; }
rm -f $O/btpad_radio.uf2
if nix shell nixpkgs#gcc-arm-embedded -c arm-none-eabi-objdump -h $B/modxo_$PINOUT.elf | grep -q '\.btpad_fw'; then
  # the radio firmware alone (last bank, 0x1C0000): with a packer-made PrometheOS .uf2, flash this one too
  nix shell nixpkgs#gcc-arm-embedded -c arm-none-eabi-objcopy -O binary -j .btpad_fw $B/modxo_$PINOUT.elf $O/btpad_radio.bin
  $B/_deps/picotool/picotool uf2 convert $O/btpad_radio.bin $O/btpad_radio.uf2 --offset 0x101C0000 --family rp2040 >/dev/null
  rm $O/btpad_radio.bin
fi
{ echo "upstream $UPSTREAM $PIN"; git -C $SRC log --format='patch %h %s' "$PIN..HEAD";
  git -C $SRC diff --quiet || echo "DIRTY: uncommitted changes in build/src"; } > build/out/modxo_$PINOUT.txt
cat build/out/modxo_$PINOUT.txt
ls -l build/out/*$PINOUT* build/out/btpad_radio.uf2 2>/dev/null || true
