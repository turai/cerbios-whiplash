#!/usr/bin/env bash
# Run the plugin loader under qemu-i386 against a fake kernel and a fake E:.
set -euo pipefail
cd "$(dirname "$0")"
L=${RXDK_LLVM:-$HOME/.local/share/rxdk/llvm/xbox-linux-x64/bin}
W=${TMPDIR:-/tmp}/plugin-loader-test
"$L/clang" -std=c23 --target=i386-unknown-linux-gnu -ffreestanding -fno-builtin -fno-stack-protector -fno-pic \
  -mno-sse -O1 -w -c harness.c -o "$W.o" 2>&1
"$L/clang" -std=c23 --target=i386-unknown-linux-gnu -ffreestanding -fno-builtin -O1 -c ../crt.c -o "$W-crt.o"
"$L/ld.lld" -static -e _start --image-base=0x08048000 -o "$W" "$W.o" "$W-crt.o"
../../plugins/build.sh >/dev/null
rm -rf "$W.e"; mkdir -p "$W.e/Cerbios/Plugins/sub.dll"
cp ../../plugins/build/ledtest.dll "$W.e/Cerbios/Plugins/10-ledtest.dll"
cp ../../plugins/build/fanquiet.dll "$W.e/Cerbios/Plugins/30-fanquiet.dll"
mkdir -p "$W.e/Cerbios"
cp ../../plugins/build/titlepatch.dll "$W.e/Cerbios/Plugins/40-titlepatch.dll"
cat > "$W.e/Cerbios/titlepatches.txt" <<'TP'
# title    address     original : patch
4D530064   0x11000     75 0F : EB 0F        ; jne -> jmp
4D530064   f0x1004     B8 E0 01 00 00 | B8 D0 02 00 00
4D530064   0x11009     75 02 EB 02          ; original differs (74 02): skipped
12345678   0x11000     75 0F EB 0F          ; other title: ignored
4D530064   0x900000    00 01                ; not loaded: skipped
this line is garbage
TP
cp ../../plugins/build/ledtest.dll "$W.e/Cerbios/Plugins/05-second.DLL"
echo junk > "$W.e/Cerbios/Plugins/20-broken.dll"
echo text > "$W.e/Cerbios/Plugins/readme.txt"
echo "=== fanquiet, no ini key"; qemu-i386 "$W" "$W.e" | grep -E "fanquiet|fan result|FAIL"
printf "FANSPEED = 0\r\n  ocfanboost=False ; quiet please\r\n" > "$W.e/Cerbios/cerbios.ini"
head -c 70000 /dev/zero | tr "\0" x > "$W.e/Cerbios/30-fanquiet.log"
echo "=== normal boot"; qemu-i386 "$W" "$W.e"
echo "=== tray open (0x10)"; qemu-i386 "$W" "$W.e" 10 | grep -E "dbg|OK|FAIL"
echo "=== no DVD drive (DriveSetup 2), SMC reports open"; qemu-i386 "$W" "$W.e" 10 2 | grep -E "dbg|OK|FAIL"
echo "=== Cerbios recovery (eject power-on, boot flags 0xA00): 0 plugins"; qemu-i386 "$W" "$W.e" 0 2 a00 | grep -cE "calling entry" | sed 's/^/plugins called: /' || true
echo "=== tray-eject boot flag (0x40): 0 plugins"; qemu-i386 "$W" "$W.e" 0 2 248 | grep -cE "calling entry" | sed 's/^/plugins called: /' || true
echo "=== warm reboot / IGR (boot flags 0x210): plugins load"; qemu-i386 "$W" "$W.e" 0 2 210 | grep -cE "calling entry" | sed 's/^/plugins called: /' || true
echo "=== 64 MB: the contiguous memory limit stays"; qemu-i386 "$W" "$W.e" 0 2 210 1 | grep -E "contiguous|FAIL"
echo "=== stale .loading flag"; touch "$W.e/Cerbios/Plugins/.loading"; qemu-i386 "$W" "$W.e" | grep -E "dbg|deleted|OK|FAIL"
echo "=== next boot loads again"; qemu-i386 "$W" "$W.e" | grep -cE "thread terminated|PsCreate" | sed 's/^/plugin events: /'
echo "=== no plugin dir"; rm -rf "$W.e/Cerbios/Plugins"; qemu-i386 "$W" "$W.e" | grep -E "dbg|OK|FAIL"
