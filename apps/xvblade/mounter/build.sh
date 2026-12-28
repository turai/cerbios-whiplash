#!/usr/bin/env bash
# mounter.c -> ../src/mounter.bin, which xvbx has built in. Run it after a
# change to mounter.c and commit both. Needs clang and ld.lld (RXDK's, or RXDK=).
set -euo pipefail
cd "$(dirname "$0")"
L=${RXDK:-$HOME/.local/share/rxdk}/llvm/xbox-linux-x64/bin
O=$(mktemp -d); trap 'rm -rf "$O"' EXIT
"$L/clang" -std=c23 --target=i386-unknown-none-elf -march=pentium3 -mno-sse -mno-mmx -ffreestanding -fno-builtin \
  -fno-stack-protector -fno-pic -fno-asynchronous-unwind-tables -Os -Wall -Wextra -c mounter.c -o "$O/mounter.o"
cat > "$O/mounter.ld" <<'LD'
SECTIONS {
  . = 0x11000;
  .text : { *(.head) *(.imports) *(.text*) *(.rodata*) }
  /DISCARD/ : { *(.comment) *(.note*) }
  .data : { *(.data*) *(.bss*) *(COMMON) }
  ASSERT(SIZEOF(.data) == 0, "mounter.c must have no writable data")
}
LD
"$L/ld.lld" -m elf_i386 -T "$O/mounter.ld" --oformat=binary "$O/mounter.o" -o ../src/mounter.bin
ls -l ../src/mounter.bin
