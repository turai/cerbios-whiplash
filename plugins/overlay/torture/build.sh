#!/usr/bin/env bash
# torture.c -> plugins/build/torture/torture.dll (as plugins/build.sh builds; run that first, for crt.obj)
set -euo pipefail
cd "$(dirname "$0")"
R=${RXDK:-$HOME/.local/share/rxdk}
L=$R/llvm/xbox-linux-x64/bin
B=../../build
mkdir -p $B/torture
"$L/clang" -std=c23 --target=i386-pc-win32 -ffreestanding -fno-builtin -fno-stack-protector -mno-sse -mno-mmx -O2 -Wall \
  "-I$R/sdk/include" -c torture.c -o $B/torture/torture.obj
"$L/lld" -flavor link /nologo /dll /nodefaultlib /entry:PluginEntry /base:0x10000 /driver /align:32 /filealign:32 \
  /dynamicbase /subsystem:native /out:$B/torture/torture.dll $B/torture/torture.obj $B/crt.obj "$R/sdk/lib/libkernel.lib"
echo "built plugins/build/torture/torture.dll"
