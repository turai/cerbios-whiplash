#!/usr/bin/env bash
# Build the Cerbios ROM module (plugin loader): build/module.sys, a PE32 with
# base relocations and no imports. Needs the RXDK toolchain.
set -euo pipefail
cd "$(dirname "$0")"
L=${RXDK_LLVM:-$HOME/.local/share/rxdk/llvm/xbox-linux-x64/bin}
CF="-std=c23 --target=i386-pc-win32 -ffreestanding -fno-builtin -fno-stack-protector -mno-sse -mno-mmx -Oz -Wall"
mkdir -p build
"$L/clang" $CF -c loader.c -o build/loader.obj
"$L/clang" $CF -c crt.c -o build/crt.obj
# /driver /align:32: sections packed, not a page each; it stays in RAM
"$L/lld" -flavor link /nologo /dll /nodefaultlib /entry:ModuleEntry \
  /driver /align:32 /filealign:32 /base:0x10000 /dynamicbase /subsystem:native /out:build/module.sys \
  build/loader.obj build/crt.obj
echo "built build/module.sys"
