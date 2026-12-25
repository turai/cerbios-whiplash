#include "cerbios.h"
#include "lzx.h"
#include "module.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>

#define TOP_SIZE 0x200
#define TABLE_SIZE (9 * 4)
#define BLDR_SIZE_FIELD 0x44
#define KERNEL_DATA_SIZE_FIELD 0x2C

typedef struct {
    u32 init_size, packed_start, logo_packed, logo_size, kernel_packed, overlay_packed, config_size, bldr_address, bldr_size;
} Table;

typedef struct {
    size_t rom_size, logo, kernel, overlay, config, bldr;
    Table table;
} Layout;

typedef struct {
    Bytes init, filler, logo, kernel, overlay, config, bldr, top;
    Bytes packed[3];
} Parts;

enum { PACKED_LOGO, PACKED_KERNEL, PACKED_OVERLAY };

static const char *const original_streams[3] = { "orig/logo.lzx", "orig/krnl.lzx", "orig/overlay.lzx" };

static Table table_read(const u8 *p)
{
    u32 v[9];
    for (int i = 0; i < 9; i++) v[i] = read32(p + i * 4);
    return (Table){ v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8] };
}

static void table_write(u8 *p, Table t)
{
    u32 v[9] = { t.init_size, t.packed_start, t.logo_packed, t.logo_size, t.kernel_packed, t.overlay_packed, t.config_size, t.bldr_address, t.bldr_size };
    for (int i = 0; i < 9; i++) write32(p + i * 4, v[i]);
}

static u32 rom_address(size_t rom_size, size_t offset) { return (u32)(0xFF100000ull - (rom_size - offset)); }

static bool valid_rom_size(size_t size) { return size == 0x40000 || size == 0x80000 || size == 0x100000; }

static bool layout_parse(Bytes rom, Layout *l)
{
    l->rom_size = rom.size;
    if (!valid_rom_size(rom.size)) return fail("unexpected ROM size %#zx", rom.size);

    size_t top = rom.size - TOP_SIZE;
    Table t = l->table = table_read(rom.data + top - TABLE_SIZE);
    if (t.bldr_size < 0x100 || t.bldr_size > top) return fail("not a Cerbios image (bad 2BL size in param table)");

    l->bldr = top - t.bldr_size;
    if (t.bldr_address != rom_address(rom.size, l->bldr))
        return fail("not a Cerbios image (2BL at %#x, expected %#x)", t.bldr_address, rom_address(rom.size, l->bldr));

    u32 sizes[4] = { t.config_size, t.overlay_packed, t.kernel_packed, t.logo_packed };
    size_t *offsets[4] = { &l->config, &l->overlay, &l->kernel, &l->logo };
    size_t offset = l->bldr;
    for (int i = 0; i < 4; i++) {
        if (sizes[i] > offset) return fail("param table sizes exceed ROM");
        *offsets[i] = offset -= sizes[i];
    }

    if (l->logo != t.packed_start || t.init_size > l->logo)
        return fail("param table inconsistent: logo at %#zx, packed_start %#x, init table %#x", l->logo, t.packed_start, t.init_size);
    return true;
}

static void layout_print(const Layout *l)
{
    const Table *t = &l->table;
    printf("  offset    size     region\n");
    printf("  0x%05x  0x%05x  %s\n", 0, t->init_size, "init tbl");
    printf("  0x%05x  0x%05zx  %s\n", t->init_size, l->logo - t->init_size, "free");
    printf("  0x%05zx  0x%05x  %-10s LZX -> %#x\n", l->logo, t->logo_packed, "logo", t->logo_size);
    printf("  0x%05zx  0x%05x  %-10s LZX\n", l->kernel, t->kernel_packed, "kernel");
    printf("  0x%05zx  0x%05x  %-10s LZX\n", l->overlay, t->overlay_packed, "overlay");
    printf("  0x%05zx  0x%05x  %s\n", l->config, t->config_size, "config");
    printf("  0x%05zx  0x%05x  %-10s @ %#010x\n", l->bldr, t->bldr_size, "2BL", t->bldr_address);
    printf("  0x%05zx  0x%05x  %s\n", l->rom_size - TOP_SIZE, TOP_SIZE, "top");
}

static Bytes slice(Bytes b, size_t from, size_t to) { return bytes_copy(b.data + from, to - from); }

static bool unpack_stream(const char *name, Bytes packed, Bytes *out)
{
    if (lzx_decompress(packed.data, packed.size, out)) return true;
    return fail("%s: could not decompress", name);
}

static void parts_free(Parts *p)
{
    Bytes *all[] = { &p->init, &p->filler, &p->logo, &p->kernel, &p->overlay, &p->config, &p->bldr, &p->top, &p->packed[0], &p->packed[1], &p->packed[2] };
    for (size_t i = 0; i < sizeof all / sizeof *all; i++) bytes_free(all[i]);
}

static bool extract(Bytes rom, Layout *l, Parts *p)
{
    *p = (Parts){ 0 };
    if (!layout_parse(rom, l)) return false;

    p->packed[PACKED_LOGO] = slice(rom, l->logo, l->kernel);
    p->packed[PACKED_KERNEL] = slice(rom, l->kernel, l->overlay);
    p->packed[PACKED_OVERLAY] = slice(rom, l->overlay, l->config);
    p->init = slice(rom, 0, l->table.init_size);
    p->filler = slice(rom, l->table.init_size, l->logo);
    p->config = slice(rom, l->config, l->bldr);
    p->bldr = slice(rom, l->bldr, rom.size - TOP_SIZE);
    p->top = slice(rom, rom.size - TOP_SIZE, rom.size);

    bool ok = unpack_stream("logo", p->packed[PACKED_LOGO], &p->logo)
           && unpack_stream("kernel", p->packed[PACKED_KERNEL], &p->kernel)
           && unpack_stream("overlay", p->packed[PACKED_OVERLAY], &p->overlay);
    if (ok && p->logo.size != l->table.logo_size)
        ok = fail("logo size %zu != table %u", p->logo.size, l->table.logo_size);
    if (!ok) parts_free(p);
    return ok;
}

bool cerbios_unpack(const char *bios_path, const char *out_dir)
{
    Bytes rom;
    Layout l;
    Parts p;
    if (!file_read(bios_path, &rom)) return fail("read %s", bios_path);
    if (!extract(rom, &l, &p)) return false;

    printf("Cerbios image, %zu KiB\n", l.rom_size / 1024);
    layout_print(&l);

    struct { const char *name; Bytes *data; } files[] = {
        { "inittbl.bin", &p.init }, { "filler.bin", &p.filler }, { "logo.svg", &p.logo },
        { "krnl.img", &p.kernel }, { "overlay.bin", &p.overlay }, { "config.bin", &p.config },
        { "bldr.bin", &p.bldr }, { "top.bin", &p.top },
        { original_streams[0], &p.packed[0] }, { original_streams[1], &p.packed[1] }, { original_streams[2], &p.packed[2] },
    };
    bool ok = make_dir(path_join(out_dir, "orig"));
    for (size_t i = 0; ok && i < sizeof files / sizeof *files; i++)
        ok = file_write(path_join(out_dir, files[i].name), files[i].data->data, files[i].data->size);

    if (ok) {
        printf("wrote components to %s\n", out_dir);
        printf("(orig/*.lzx are the original compressed streams; pack reuses them when the\n");
        printf(" matching component is unchanged, so an untouched repack is byte-identical)\n");
    }
    parts_free(&p);
    bytes_free(&rom);
    return ok;
}

static size_t overlay_header(Bytes kernel)
{
    if (kernel.size < 0x40) return 0;
    size_t nt = read32(kernel.data + 0x3C);
    if (nt + 24 > kernel.size) return 0;
    size_t header = nt + 24 + read16(kernel.data + nt + 20) + read16(kernel.data + nt + 6) * 40;
    if (header + 40 > kernel.size || !read32(kernel.data + header + 36)) return 0;
    return header;
}

static Bytes compress(const char *name, Bytes data, Bytes original)
{
    Bytes unpacked;
    if (original.size && lzx_decompress(original.data, original.size, &unpacked)) {
        bool same = bytes_equal(unpacked, data);
        bytes_free(&unpacked);
        if (same) {
            printf("  %-8s unchanged, reusing original stream (%zu bytes)\n", name, original.size);
            return bytes_copy(original.data, original.size);
        }
    }
    Bytes packed = lzx_compress(data.data, data.size);
    printf("  %-8s compressed %zu -> %zu bytes\n", name, data.size, packed.size);
    return packed;
}

static bool read_part(const char *dir, const char *name, Bytes *out, bool required)
{
    *out = (Bytes){ 0 };
    if (file_read(path_join(dir, name), out)) return true;
    return !required || fail("read %s", name);
}

bool cerbios_pack(const char *dir, const char *out_path)
{
    Parts p = { 0 };
    Bytes module = { 0 }, module_packed = { 0 };
    bool ok = read_part(dir, "inittbl.bin", &p.init, true)
           && read_part(dir, "filler.bin", &p.filler, false)
           && read_part(dir, "logo.svg", &p.logo, true)
           && read_part(dir, "krnl.img", &p.kernel, true)
           && read_part(dir, "overlay.bin", &p.overlay, true)
           && read_part(dir, "config.bin", &p.config, true)
           && read_part(dir, "bldr.bin", &p.bldr, true)
           && read_part(dir, "top.bin", &p.top, true)
           && read_part(dir, "module.sys", &module, false);
    for (int i = 0; i < 3; i++) read_part(dir, original_streams[i], &p.packed[i], false);
    if (!ok) return false;

    if (p.top.size != TOP_SIZE) return fail("top.bin must be %d bytes", TOP_SIZE);
    if (p.bldr.size < BLDR_SIZE_FIELD + 4 + TABLE_SIZE) return fail("bldr.bin too small");

    size_t rom_size = p.init.size + p.filler.size + p.packed[0].size + p.packed[1].size + p.packed[2].size + p.config.size + p.bldr.size + TOP_SIZE;
    rom_size = rom_size <= 0x40000 ? 0x40000 : rom_size <= 0x80000 ? 0x80000 : rom_size <= 0x100000 ? 0x100000 : 0;
    if (!rom_size) return fail("components exceed 1 MiB");

    size_t data_size = read32(p.kernel.data + KERNEL_DATA_SIZE_FIELD);
    if (data_size != p.config.size)
        return fail("config.bin is %zu bytes but the kernel header (+0x2C) expects %zu", p.config.size, data_size);

    printf("packing %zu KiB Cerbios image\n", rom_size / 1024);
    size_t top_offset = rom_size - TOP_SIZE;
    size_t bldr_offset = top_offset - p.bldr.size;
    size_t config_offset = bldr_offset - p.config.size;

    size_t header = overlay_header(p.kernel);
    if (!header) return fail("kernel has no overlay section header");

    u32 original_init;
    if (module.size) {
        u32 overlay_address = 0x80010000 + read32(p.kernel.data + header + 0x14);
        if (!module_install(&p.kernel, &p.overlay, overlay_address, module, rom_address(rom_size, p.init.size), &module_packed)) return false;
    } else if (module_strip_stub(&p.overlay, &original_init)) {
        return fail("overlay carries a module stub but module.sys is missing");
    }

    Bytes logo_packed = compress("logo", p.logo, p.packed[PACKED_LOGO]);
    Bytes overlay_packed = compress("overlay", p.overlay, p.packed[PACKED_OVERLAY]);
    if (overlay_packed.size > config_offset) return fail("overlay does not fit");
    size_t overlay_offset = config_offset - overlay_packed.size;

    struct { size_t field; u32 value; } fields[] = {
        { 16, (u32)p.overlay.size },
        { 24, rom_address(rom_size, overlay_offset) },
        { 28, (u32)overlay_packed.size },
    };
    for (size_t i = 0; i < 3; i++) {
        u8 *at = p.kernel.data + header + fields[i].field;
        if (read32(at) == fields[i].value) continue;
        printf("  kernel   overlay header +%#zx: %#x -> %#x\n", fields[i].field, read32(at), fields[i].value);
        write32(at, fields[i].value);
    }
    Bytes kernel_packed = compress("kernel", p.kernel, p.packed[PACKED_KERNEL]);

    if (kernel_packed.size > overlay_offset) return fail("kernel does not fit");
    size_t kernel_offset = overlay_offset - kernel_packed.size;
    if (logo_packed.size > kernel_offset) return fail("logo does not fit");
    size_t logo_offset = kernel_offset - logo_packed.size;
    size_t free_start = p.init.size + module_packed.size;
    if (logo_offset < free_start)
        return fail("image too large: %zu bytes over the %zu KiB ROM", free_start - logo_offset, rom_size / 1024);

    Table table = {
        (u32)p.init.size, (u32)logo_offset, (u32)logo_packed.size, (u32)p.logo.size,
        (u32)kernel_packed.size, (u32)overlay_packed.size, (u32)p.config.size,
        rom_address(rom_size, bldr_offset), (u32)p.bldr.size,
    };
    table_write(p.bldr.data + p.bldr.size - TABLE_SIZE, table);
    write32(p.bldr.data + BLDR_SIZE_FIELD, (u32)p.bldr.size);

    Bytes rom = bytes_new(rom_size);
    memset(rom.data, 0xFF, rom_size);
    memcpy(rom.data, p.init.data, p.init.size);
    memcpy(rom.data + p.init.size, module_packed.data, module_packed.size);
    memcpy(rom.data + free_start, p.filler.data, min_size(logo_offset - free_start, p.filler.size));
    memcpy(rom.data + logo_offset, logo_packed.data, logo_packed.size);
    memcpy(rom.data + kernel_offset, kernel_packed.data, kernel_packed.size);
    memcpy(rom.data + overlay_offset, overlay_packed.data, overlay_packed.size);
    memcpy(rom.data + config_offset, p.config.data, p.config.size);
    memcpy(rom.data + bldr_offset, p.bldr.data, p.bldr.size);
    memcpy(rom.data + top_offset, p.top.data, TOP_SIZE);

    Layout check_layout;
    Parts check;
    if (!extract(rom, &check_layout, &check)) return fail("self-check failed: the new image does not parse");
    struct { const char *name; Bytes got, want; } checks[] = {
        { "logo", check.logo, p.logo }, { "kernel", check.kernel, p.kernel }, { "overlay", check.overlay, p.overlay },
        { "config", check.config, p.config }, { "2BL", check.bldr, p.bldr },
    };
    for (size_t i = 0; i < sizeof checks / sizeof *checks; i++)
        if (!bytes_equal(checks[i].got, checks[i].want)) return fail("self-check failed: %s differs after repack", checks[i].name);
    layout_print(&check_layout);
    printf("  free space: %zu bytes\n", logo_offset - free_start);

    ok = file_write(out_path, rom.data, rom.size);
    if (ok) printf("wrote %s\n", out_path);

    parts_free(&check);
    parts_free(&p);
    Bytes *rest[] = { &module, &module_packed, &logo_packed, &overlay_packed, &kernel_packed, &rom };
    for (size_t i = 0; i < sizeof rest / sizeof *rest; i++) bytes_free(rest[i]);
    return ok;
}

bool cerbios_mirror(const char *path, const char *flash_size)
{
    char size[16] = { 0 };
    for (size_t i = 0; flash_size[i] && i < sizeof size - 1; i++) size[i] = (char)toupper((unsigned char)flash_size[i]);
    size_t length = strlen(size);
    if (length && size[length - 1] == 'B') size[--length] = 0;

    size_t want = !strcmp(size, "256K") ? 0x40000 : !strcmp(size, "512K") ? 0x80000
                : !strcmp(size, "1M") || !strcmp(size, "1024K") ? 0x100000 : 0;
    if (!want) return fail("flash size %s (use 256K, 512K or 1M)", flash_size);

    Bytes image;
    if (!file_read(path, &image)) return fail("read %s", path);
    if (want < image.size || want % image.size) return fail("cannot mirror a %zu KiB image to %s", image.size / 1024, flash_size);

    Bytes out = bytes_new(want);
    for (size_t at = 0; at < want; at += image.size) memcpy(out.data + at, image.data, image.size);
    bool ok = file_write(path, out.data, out.size);
    if (ok) printf("mirrored to %zu KiB (%zux)\n", want / 1024, want / image.size);
    bytes_free(&image);
    bytes_free(&out);
    return ok;
}
