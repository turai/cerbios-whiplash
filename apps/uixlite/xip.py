#!/usr/bin/env python3
"""Lists, extracts and repacks the dashboard's XIP archives (xboxdashdata.185ead00/*.xip).

    xip.py list    ARCHIVE.xip
    xip.py extract ARCHIVE.xip DIR             every stored file (meshes are ranges, see below)
    xip.py replace ARCHIVE.xip OUT.xip NAME=FILE [NAME=FILE ...]

Layout (little-endian, measured on the 5960 dashboard and UIX Lite's XIPs):

    0x00  "XIP0"
    0x04  u32  data start (the end of the name strings, no padding)
    0x08  u16  file count, u16 name count (equal)
    0x0C  u32  data size
    0x10  files[count]: u32 offset, u32 size, u32 type, u32 timestamp (0)
          names[count]: u16 file index, u16 offset into the strings
          the names, NUL-terminated ASCII
          data: the stored files back to back, in offset order, no gaps

Types: 0 script (.xap), 2 texture (.xbx), 4 mesh, 5 index buffer, 6 vertex
buffer. A mesh is not stored: its offset and size select a range of the
archive's shared index/vertex buffers (~N.ib, ~N.vb), so they never move.

replace swaps the contents of stored files that already exist (scripts or
textures) and shifts the offsets of the data after them. Names, order and
everything else stay as they were: an archive replaced with its own files
comes out byte-identical.
"""
import struct
import sys

MAGIC = b"XIP0"
MESH = 4
TYPES = {0: "script", 2: "texture", 4: "mesh", 5: "index buffer", 6: "vertex buffer"}


class Xip:
    def __init__(self, data):
        if data[:4] != MAGIC:
            raise ValueError("not an XIP archive (no XIP0 header)")
        self.start, files, names, self.size = struct.unpack_from("<IHHI", data, 4)
        if files != names:
            raise ValueError(f"{files} files but {names} names")
        self.header = data[:self.start]
        self.files = [list(struct.unpack_from("<4I", data, 16 + i * 16)) for i in range(files)]
        table = 16 + files * 16
        strings = table + names * 4
        self.names = {}
        for i in range(names):
            index, offset = struct.unpack_from("<HH", data, table + i * 4)
            end = data.index(b"\0", strings + offset)
            self.names[data[strings + offset:end].decode("ascii")] = index
        self.data = data[self.start:]
        if len(self.data) != self.size:
            raise ValueError(f"data is {len(self.data):#x} bytes, header says {self.size:#x}")

    def stored(self):
        """The stored files in data order: (name, index)."""
        by_index = {i: n for n, i in self.names.items()}
        order = [i for i, f in enumerate(self.files) if f[2] != MESH]
        order.sort(key=lambda i: self.files[i][0])
        position = 0
        for i in order:
            if self.files[i][0] != position:
                raise ValueError(f"{by_index[i]}: data not back to back at {position:#x}")
            position += self.files[i][1]
        if position != self.size:
            raise ValueError("stored files do not fill the data")
        return [(by_index[i], i) for i in order]

    def contents(self, name):
        offset, size, kind, _ = self.files[self.names[name]]
        if kind == MESH:
            raise ValueError(f"{name} is a mesh (a range of the shared buffers), not a stored file")
        return self.data[offset:offset + size]

    def replace(self, new):
        """new: name -> bytes. Returns the archive with those files' contents swapped."""
        for name in new:
            if name not in self.names:
                raise ValueError(f"{name} is not in the archive (replace does not add files)")
            if self.files[self.names[name]][2] == MESH:
                raise ValueError(f"{name} is a mesh, it cannot be replaced")
        files = [list(f) for f in self.files]
        data = bytearray()
        for name, i in self.stored():
            blob = new.get(name, self.contents(name))
            files[i][0], files[i][1] = len(data), len(blob)
            data += blob
        header = bytearray(self.header)
        struct.pack_into("<I", header, 12, len(data))
        for i, f in enumerate(files):
            struct.pack_into("<4I", header, 16 + i * 16, *f)
        return bytes(header + data)


def main(argv):
    if len(argv) < 3 or argv[1] not in ("list", "extract", "replace"):
        sys.exit(__doc__)
    xip = Xip(open(argv[2], "rb").read())
    if argv[1] == "list":
        by_index = {i: n for n, i in xip.names.items()}
        for i, (offset, size, kind, _) in enumerate(xip.files):
            print(f"{TYPES.get(kind, kind):13} {offset:8x} {size:8x}  {by_index[i]}")
    elif argv[1] == "extract":
        import os
        if len(argv) != 4:
            sys.exit(__doc__)
        os.makedirs(argv[3], exist_ok=True)
        for name, _ in xip.stored():
            with open(os.path.join(argv[3], name), "wb") as out:
                out.write(xip.contents(name))
    else:
        if len(argv) < 5:
            sys.exit(__doc__)
        new = {}
        for pair in argv[4:]:
            name, _, path = pair.partition("=")
            new[name] = open(path, "rb").read()
        with open(argv[3], "wb") as out:
            out.write(xip.replace(new))


if __name__ == "__main__":
    try:
        main(sys.argv)
    except (ValueError, OSError) as error:
        sys.exit(f"xip.py: {error}")
