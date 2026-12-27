#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""jmp2tp: turns a .jmp patch (Jay's Magic Patcher: '0xOFFSET:HEX' lines for
an XBE, grouped under '#' comments) into titlepatch lines, taking each patch's
original bytes from the game itself, so titlepatch applies it only to that
exact XBE and leaves the files on disk alone.

  jmp2tp.py PATCH.jmp GAME [--list] [--on N ...] [--off N ...] >> titlepatches.txt

GAME is the game's default.xbe, an ISO (XISO or full redump) or a CCI
(name.cci or the first part of a split set). Option groups whose comment says
'[-]' or '(OFF)' are left out unless turned on with --on; --list shows the
groups and their numbers. Needs only the Python standard library.
"""
import argparse, os, re, struct, sys, zlib

SECTOR = 2048
XBOX_MAGIC = b"MICROSOFT*XBOX*MEDIA"
MAX_BYTES = 64  # titlepatch's longest patch per line


def fail(msg):
    sys.exit(f"jmp2tp: {msg}")


def lz4_block(src, size):
    """Decodes one LZ4 block of `size` bytes."""
    out, i = bytearray(), 0
    while True:
        token = src[i]; i += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = src[i]; i += 1; lit += b
                if b != 255: break
        out += src[i:i + lit]; i += lit
        if i >= len(src): break
        off = src[i] | src[i + 1] << 8; i += 2
        n = token & 15
        if n == 15:
            while True:
                b = src[i]; i += 1; n += b
                if b != 255: break
        n += 4
        if off == 0 or off > len(out): fail("corrupt CCI block")
        for _ in range(n): out.append(out[-off])
    if len(out) != size: fail("corrupt CCI block")
    return bytes(out)


class Cci:
    """Sector reads from a CCI, split sets included."""
    def __init__(self, path):
        m = re.match(r"(.*)\.(\d+)\.cci$", path, re.I)
        paths = [path]
        if m:
            paths, n = [], 1
            while os.path.exists(f"{m[1]}.{n}.cci"):
                paths.append(f"{m[1]}.{n}.cci"); n += 1
        self.parts, first = [], 0
        for p in paths:
            f = open(p, "rb")
            h = f.read(32)
            if h[:4] != b"CCIM": fail(f"{p}: not a CCI")
            size, index_offset = struct.unpack_from("<QQ", h, 8)
            n = size // SECTOR
            f.seek(index_offset)
            index = struct.unpack(f"<{n + 1}I", f.read((n + 1) * 4))
            self.parts.append((f, first, index))
            first += n

    def read(self, sector, count):
        out = b""
        for s in range(sector, sector + count):
            for f, first, index in self.parts:
                if first <= s < first + len(index) - 1:
                    k = s - first
                    a, b = (index[k] & 0x7FFFFFFF) << 2, (index[k + 1] & 0x7FFFFFFF) << 2
                    f.seek(a); block = f.read(b - a)
                    out += lz4_block(block[1:len(block) - block[0]], SECTOR) if index[k] & 0x80000000 else block
                    break
            else:
                fail("read past the end of the CCI")
        return out


class Iso:
    def __init__(self, path):
        self.f = open(path, "rb")
        for base in (0, 0x18300000):
            self.f.seek(base + 32 * SECTOR)
            if self.f.read(20) == XBOX_MAGIC:
                self.base = base; return
        fail(f"{path}: no Xbox filesystem")

    def read(self, sector, count):
        self.f.seek(self.base + sector * SECTOR)
        return self.f.read(count * SECTOR)


def xbe_from_image(image):
    vd = image.read(32, 1)
    if vd[:20] != XBOX_MAGIC: fail("no Xbox filesystem in the image")
    root, size = struct.unpack_from("<II", vd, 20)
    d = image.read(root, -(-size // SECTOR))[:size]
    stack = [0]
    while stack:
        p = stack.pop() * 4
        if p + 14 > len(d): continue
        left, right, sec, length, _, name_len = struct.unpack_from("<HHIIBB", d, p)
        if left == 0xFFFF and right == 0xFFFF: continue
        if d[p + 14:p + 14 + name_len].lower() == b"default.xbe":
            return image.read(sec, -(-length // SECTOR))[:length]
        stack += [c for c in (left, right) if c]
    fail("no default.xbe in the image's root")


def load_xbe(path):
    lower = path.lower()
    if lower.endswith(".cci"): return xbe_from_image(Cci(path))
    if lower.endswith(".iso"): return xbe_from_image(Iso(path))
    return open(path, "rb").read()


def parse_jmp(text):
    """Groups: (comment, [(offset, bytes)]) in file order, and the header fields."""
    fields, groups, comment, new_group = {}, [], "", True
    for line in text.splitlines():
        line = line.strip()
        if not line: continue
        if line.startswith("#"):
            comment, new_group = line[1:].strip(), True
            continue
        m = re.match(r"0x([0-9a-f]+)\s*:\s*([0-9a-f]+)$", line, re.I)
        if m:
            if len(m[2]) % 2: fail(f"odd number of hex digits: {line}")
            if new_group:
                groups.append((comment, []))
                new_group = False
            groups[-1][1].append((int(m[1], 16), bytes.fromhex(m[2])))
        elif "=" in line:
            k, v = line.split("=", 1)
            fields[k.strip().lower()] = v.strip()
    return fields, groups


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("jmp"); ap.add_argument("game")
    ap.add_argument("--list", action="store_true", help="show the option groups and exit")
    ap.add_argument("--on", type=int, action="append", default=[], metavar="N")
    ap.add_argument("--off", type=int, action="append", default=[], metavar="N")
    a = ap.parse_args()

    fields, groups = parse_jmp(open(a.jmp, encoding="latin-1").read())
    x = load_xbe(a.game)
    if x[:4] != b"XBEH": fail("not an XBE")
    base, = struct.unpack_from("<I", x, 0x104)
    headers_size, = struct.unpack_from("<I", x, 0x108)
    cert, = struct.unpack_from("<I", x, 0x118)
    title, = struct.unpack_from("<I", x, cert - base + 8)
    count, section_headers = struct.unpack_from("<II", x, 0x11C)
    sections = []
    for i in range(count):
        flags, va, vsize, raw, raw_size, name = struct.unpack_from("<IIIIII", x, section_headers - base + i * 56)
        sections.append((raw, raw + raw_size, flags))

    # The JMP names the XBE it was made for: version=TITLEID (...) {CRC32} ...,
    # one CRC for each version of the game it fits
    version = fields.get("version", "")
    m = re.match(r"([0-9a-f]{8})", version, re.I)
    if m and int(m[1], 16) != title:
        fail(f"patch is for title {m[1]}, the game is {title:08X}")
    crcs = [c.upper() for c in re.findall(r"\{([0-9a-f]{8})\}", version, re.I)]
    if crcs and f"{zlib.crc32(x):08X}" not in crcs:
        fail(f"patch is for XBE CRC {' or '.join(crcs)}, the game's is {zlib.crc32(x):08X} (another version)")

    on = lambda n, c: (n in a.on) or (n not in a.off and "[-]" not in c and "(OFF)" not in c.upper())
    if a.list:
        print(f"# {fields.get('game-title', '?')}, title {title:08X}")
        for n, (c, lines) in enumerate(groups, 1):
            print(f"{n:3} {'on ' if on(n, c) else 'off'}  {c}  ({', '.join(f'{o:#x}' for o, _ in lines)})")
        return

    written, out = {}, []
    for n, (c, lines) in enumerate(groups, 1):
        if not on(n, c): continue
        for offset, new in lines:
            for k, b in enumerate(new):
                if written.get(offset + k, b) != b:
                    fail(f"group {n} ({c}) writes {offset + k:#x} differently from an earlier one: pick one with --on/--off (see --list)")
                written[offset + k] = b
            if offset + len(new) <= headers_size:
                print(f"jmp2tp: group {n} edits the XBE header at {offset:#x}: the kernel reads it before titlepatch runs, left out", file=sys.stderr)
                continue
            section = next((s for s in sections if s[0] <= offset and offset + len(new) <= s[1]), None)
            if not section:
                fail(f"group {n}: {offset:#x} is not inside one section of this XBE")
            if not section[2] & 2:
                print(f"jmp2tp: group {n}: {offset:#x} is in a section the game loads later; titlepatch will skip it", file=sys.stderr)
            original = x[offset:offset + len(new)]
            if original == new: continue
            for k in range(0, len(new), MAX_BYTES):
                out.append(f"{title:08X} f{offset + k:X} {original[k:k + MAX_BYTES].hex().upper()} : {new[k:k + MAX_BYTES].hex().upper()}  # {c}")
    print(f"# {fields.get('game-title', '?')}: {os.path.basename(a.jmp)}")
    print("\n".join(out))


if __name__ == "__main__":
    main()
