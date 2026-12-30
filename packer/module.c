#include "module.h"
#include "lzx.h"
#include <stdio.h>
#define CERBIOS_STDCALL
#include "../plugins/cerbios.h"  // the build table: where the kernel's call sites are

static const u8 stub[] = {
#embed "../module/build/modload.bin"
};

#define STUB_WORDS 10
#define STUB_DATA (sizeof stub - STUB_WORDS * 4)

#define KERNEL_BASE 0x80010000u
#define ORDINAL_MM_ALLOCATE_CONTIGUOUS 165

_Static_assert(sizeof stub <= 0x100, "loader stub must fit the overlay slack");

typedef struct {
    Bytes flat;  // from the first section on: nobody needs the headers in memory
    u32 entry, relocations, relocations_size, base;
} PeImage;

static bool load_pe(Bytes pe, PeImage *image)
{
    const u8 *p = pe.data;
    if (pe.size < 0x40 || p[0] != 'M' || p[1] != 'Z') return fail("module: not a PE file");
    size_t nt = read32(p + 0x3C);
    if (nt + 0x78 > pe.size || memcmp(p + nt, "PE\0\0", 4) || read16(p + nt + 4) != 0x14C)
        return fail("module: not an i386 PE file");

    size_t sections = read16(p + nt + 6), optional = nt + 24, optional_size = read16(p + nt + 20);
    if (read16(p + optional) != 0x10B) return fail("module: not PE32");

    image->entry = read32(p + optional + 16);
    image->base = read32(p + optional + 28);
    size_t size = read32(p + optional + 56);
    size_t directories = read32(p + optional + 92);
    if (directories > 1 && read32(p + optional + 96 + 8 + 4))
        return fail("module: has an import table; resolve kernel exports at run time instead");
    if (directories > 5) {
        image->relocations = read32(p + optional + 96 + 40);
        image->relocations_size = read32(p + optional + 96 + 44);
    }
    if (!image->relocations_size) return fail("module: no base relocations (link with /dynamicbase)");

    image->flat = bytes_new(size);
    size_t headers = min_size(min_size(read32(p + optional + 60), size), pe.size);
    memcpy(image->flat.data, p, headers);

    size_t first = size;
    for (size_t i = 0; i < sections; i++) {
        const u8 *section = p + optional + optional_size + i * 40;
        size_t address = read32(section + 12), raw = read32(section + 16), offset = read32(section + 20);
        size_t virtual_size = read32(section + 8);
        size_t n = min_size(raw, virtual_size > raw ? virtual_size : raw);
        if (address + n > size || offset + n > pe.size) return fail("module: section out of range");
        memcpy(image->flat.data + address, p + offset, n);
        if (address < first) first = address;
    }

    // The stub adds the address of a relocation block to the base: it may wrap
    if (first > image->entry || first > image->relocations || image->relocations + image->relocations_size > size)
        return fail("module: entry or relocations out of range");
    for (size_t at = image->relocations, end = at + image->relocations_size; at + 8 <= end;) {
        u32 block_size = read32(image->flat.data + at + 4);
        if (block_size < 8) break;
        write32(image->flat.data + at, read32(image->flat.data + at) - (u32)first);
        at += block_size;
    }
    image->flat.size -= first;
    memmove(image->flat.data, image->flat.data + first, image->flat.size);
    image->entry -= first;
    image->relocations -= first;
    image->base += first;
    return true;
}

static u32 kernel_export(Bytes kernel, u32 ordinal)
{
    const u8 *k = kernel.data;
    size_t exports = read32(k + read32(k + 0x3C) + 24 + 96);
    u32 index = ordinal - read32(k + exports + 16);
    if (ordinal < read32(k + exports + 16) || index >= read32(k + exports + 20)) return 0;
    u32 rva = read32(k + read32(k + exports + 28) + index * 4);
    return rva ? KERNEL_BASE + rva : 0;
}

static bool call_target(Bytes kernel, u32 site, u32 *target)
{
    size_t offset = site - KERNEL_BASE;
    if (offset + 5 > kernel.size || kernel.data[offset] != 0xE8)
        return fail("kernel: no call at %#x (different Cerbios build?)", site);
    *target = site + 5 + read32(kernel.data + offset + 1);
    return true;
}

bool module_strip_stub(Bytes *overlay, u32 *original_init)
{
    if (overlay->size < 16) return false;
    size_t pos = overlay->size - 16 + 1;
    while (pos-- > 0)
        if (!memcmp(overlay->data + pos, stub, 16)) break;
    if (pos == (size_t)-1) return false;

    *original_init = read32(overlay->data + pos + STUB_DATA);
    overlay->size = pos;
    while (overlay->size % 16 && overlay->data[overlay->size - 1] == 0) overlay->size--;
    return true;
}

// The Cerbios build of this overlay, from its version string.
static const CERBIOS_BUILD *find_build(Bytes overlay, u32 overlay_address)
{
    for (size_t b = 0; b < sizeof cerbios_builds / sizeof cerbios_builds[0]; b++) {
        char welcome[64];
        int n = snprintf(welcome, sizeof welcome, "Welcome to Cerbios v%s\n", cerbios_builds[b].version);
        size_t at = cerbios_builds[b].version_string - overlay_address;
        if (cerbios_builds[b].version_string >= overlay_address && at + n <= overlay.size && !memcmp(overlay.data + at, welcome, n))
            return &cerbios_builds[b];
    }
    return NULL;
}

bool module_install(Bytes *kernel, Bytes *overlay, u32 overlay_address, Bytes pe, u32 rom_address, Bytes *packed)
{
    const CERBIOS_BUILD *build = find_build(*overlay, overlay_address);
    if (!build) return fail("module: unknown Cerbios build (no known version string in the overlay)");
    const u32 overlay_init_call = build->kernel_overlay_init_call, lzx_call = build->kernel_lzx_call;
    printf("  Cerbios  v%s\n", build->version);

    PeImage image = { 0 };
    if (!load_pe(pe, &image)) return false;
    *packed = lzx_compress(image.flat.data, image.flat.size);

    u32 previous_init = 0, overlay_init, lzx, allocate = kernel_export(*kernel, ORDINAL_MM_ALLOCATE_CONTIGUOUS);
    bool had_stub = module_strip_stub(overlay, &previous_init);
    if (!call_target(*kernel, overlay_init_call, &overlay_init)) return false;
    if (!call_target(*kernel, lzx_call, &lzx)) return false;
    if (!allocate) return fail("kernel: no MmAllocateContiguousMemory");

    size_t stub_offset = (overlay->size + 15) & ~(size_t)15;
    u32 stub_address = overlay_address + (u32)stub_offset;
    if (overlay_init == stub_address || had_stub) {
        if (!had_stub) return fail("kernel calls a stub that is not in the overlay");
        overlay_init = previous_init;
    }

    size_t page_end = (overlay->size + 0xFFF) & ~(size_t)0xFFF;
    if (stub_offset + sizeof stub > page_end)
        printf("  note: stub extends the overlay into a new page (%#zx -> %#zx bytes)\n", overlay->size, stub_offset + sizeof stub);

    u8 patched[sizeof stub];
    memcpy(patched, stub, sizeof stub);
    u32 words[STUB_WORDS] = {
        overlay_init, allocate, lzx, rom_address, (u32)packed->size,
        (u32)image.flat.size, image.entry, image.relocations, image.relocations_size, image.base,
    };
    for (int i = 0; i < STUB_WORDS; i++) write32(patched + STUB_DATA + i * 4, words[i]);

    bytes_resize(overlay, stub_offset);
    bytes_append(overlay, patched, sizeof patched);
    write32(kernel->data + overlay_init_call - KERNEL_BASE + 1, stub_address - (overlay_init_call + 5));

    printf("  module   %zu bytes image, entry +%#x, %zu bytes LZX at %#x; stub at %#x (overlay init %#x)\n",
           image.flat.size, image.entry, packed->size, rom_address, stub_address, overlay_init);
    bytes_free(&image.flat);
    return true;
}
