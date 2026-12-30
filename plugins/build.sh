#!/usr/bin/env bash
# Build every plugin in this directory: <name>/*.c -> build/<name>.dll
# Copy the .dll files to E:\Cerbios\Plugins\ on the Xbox.
set -euo pipefail
cd "$(dirname "$0")"
R=${RXDK:-$HOME/.local/share/rxdk}
L=$R/llvm/xbox-linux-x64/bin
# -ffunction-sections -fdata-sections: the linker leaves out what a plugin does not use
CF="-std=c23 --target=i386-pc-win32 -ffreestanding -fno-builtin -fno-stack-protector -mno-sse -mno-mmx -O2 -ffunction-sections -fdata-sections -Wall -I$R/sdk/include"
mkdir -p build
"$L/clang" $CF -c ../module/crt.c -o build/crt.obj  # memcpy/memset for struct copies
"$L/clang" $CF -c note.c -o build/note.obj  # the way to the loader's log (note.h)
for d in */; do
  n=${d%/}; [ "$n" = build ] && continue
  objs=()
  extra=$(cat "$n/cflags" 2>/dev/null || true)  # optional per-plugin flags (overlay: -Os)
  [ ! -e "$n/prepare.sh" ] || bash "$n/prepare.sh"  # optional: a submodule's sources that need something else beside them (fatfsd)
  for c in "$n"/*.c; do
    o=build/$n-$(basename "$c" .c).obj
    own=$(cat "${c%.c}.cflags" 2>/dev/null || true)  # optional per-file flags, after the plugin's
    "$L/clang" $CF $extra $own -c "$c" -o "$o"; objs+=("$o")
  done
  # a library the plugin builds in (voicepad/celt.lib: CELT from a submodule): <name>.lib
  # holds its flags on the first line that is not a # comment, then its sources
  for lib in "$n"/*.lib; do
    [ -e "$lib" ] || continue
    s=$(basename "$lib" .lib); flags=; first=1
    while read -r line; do
      case "$line" in ''|'#'*) continue;; esac
      if [ $first = 1 ]; then flags=$line; first=0; continue; fi
      [ -f "$n/$line" ] || { echo "$n/$line missing: git submodule update --init" >&2; exit 1; }
      o=build/$n-$s-$(basename "$line" .c).obj
      "$L/clang" $CF $flags -c "$n/$line" -o "$o"; objs+=("$o")
    done < "$lib"
  done
  # /driver /align:32: sections packed, not a page each (the loader keeps an image in
  # one read/write allocation), up to 16 KB less RAM per plugin. No variable may ask
  # for more than 32 bytes of alignment.
  "$L/lld" -flavor link /nologo /dll /nodefaultlib /entry:PluginEntry /base:0x10000 \
    /driver /align:32 /filealign:32 \
    /dynamicbase /subsystem:native /out:build/$n.dll "${objs[@]}" build/crt.obj build/note.obj "$R/sdk/lib/libkernel.lib"
  echo "built build/$n.dll"
done
