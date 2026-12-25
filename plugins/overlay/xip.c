// xip.c: the dash's XIP0 packages.
//
// "XIP0", u32 data start, u16 entry count, u16 name count, u32 data size;
// entries at 0x10 (16 bytes: offset from the data start, size, type, 0);
// then the name table (u16 entry, u16 offset into the string pool after it).
// A mesh (.xm) entry: offset = buffer number << 24 | first index, size =
// triangle count, into "~N.ib" (u16 indices) and "~N.vb" (u32 vertex count,
// u32 FVF, vertices starting with x, y, z floats).
#include "render.h"

#define MAX_HEAD (256 * 1024)
#define MAX_SLICE (2 * 1024 * 1024)

static u16 get16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 get32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24; }

bool xip_open(Xip *xip, void *file)
{
    u8 header[16];
    xip->file = file;
    xip->head = NULL;
    if (!render_read(file, 0, header, 16) || get32(header) != 0x30504958) return false;  // "XIP0"
    xip->data_start = get32(header + 4);
    xip->count = get16(header + 8);
    xip->name_count = get16(header + 10);
    if (xip->data_start <= 16 || xip->data_start > MAX_HEAD || 16 + xip->count * 16 + xip->name_count * 4 > xip->data_start)
        return false;
    xip->head = render_alloc(xip->data_start - 16 + 1);
    if (!xip->head) return false;
    if (!render_read(file, 16, xip->head, xip->data_start - 16)) {
        xip_close(xip);
        return false;
    }
    xip->head[xip->data_start - 16] = 0;
    return true;
}

void xip_close(Xip *xip)
{
    if (xip->head) render_free(xip->head);
    xip->head = NULL;
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

bool xip_find(const Xip *xip, const char *name, XipEntry *entry)
{
    const u8 *table = xip->head + xip->count * 16;
    const char *pool = (const char *)table + xip->name_count * 4;
    const char *end = (const char *)xip->head + (xip->data_start - 16);
    for (u32 k = 0; k < xip->name_count; k++) {
        u32 index = get16(table + k * 4), at = get16(table + k * 4 + 2);
        const char *s = pool + at, *n = name;
        if (index >= xip->count || s >= end) continue;
        while (*s && *n && lower(*s) == lower(*n)) s++, n++;
        if (*s || *n) continue;
        const u8 *e = xip->head + index * 16;
        entry->offset = get32(e), entry->size = get32(e + 4), entry->type = get32(e + 8);
        return true;
    }
    return false;
}

char *xip_load(const Xip *xip, const char *name, u32 *size)
{
    XipEntry e;
    if (!xip_find(xip, name, &e) || e.size > 4 * 1024 * 1024) return NULL;
    char *data = render_alloc(e.size + 1);
    if (!data) return NULL;
    if (!render_read(xip->file, xip->data_start + e.offset, data, e.size)) {
        render_free(data);
        return NULL;
    }
    data[e.size] = 0;
    if (size) *size = e.size;
    return data;
}

// NORMPACKED3: x and y 11 bits, z 10, each signed (the D3D format).
static float unpack(u32 bits, u32 width)
{
    int v = (int)(bits << (32 - width)) >> (32 - width);
    return v / (float)((1u << (width - 1)) - 1);
}

float *xip_mesh(const Xip *xip, const char *name, u32 *triangles, float **normals)
{
    return xip_mesh_uv(xip, name, triangles, normals, NULL);
}

// As xip_mesh, and the texture coordinates (u, v per corner) where the
// vertices have them (stride 24: position, packed normal, u, v).
float *xip_mesh_uv(const Xip *xip, const char *name, u32 *triangles, float **normals, float **uvs)
{
    if (normals) *normals = NULL;
    if (uvs) *uvs = NULL;
    XipEntry mesh, ib, vb;
    char buffer_name[8] = { '~', '0', '.', 'i', 'b', 0 };
    if (!xip_find(xip, name, &mesh) || mesh.type != 4 || !mesh.size || mesh.size > 200000) return NULL;
    buffer_name[1] = (char)('0' + (mesh.offset >> 24));
    if (!xip_find(xip, buffer_name, &ib)) return NULL;
    buffer_name[3] = 'v';
    if (!xip_find(xip, buffer_name, &vb)) return NULL;

    u32 first = mesh.offset & 0xFFFFFF, count = mesh.size * 3;
    if ((first + count) * 2 > ib.size) return NULL;
    u16 *indices = render_alloc(count * 2);
    float *out = NULL;
    u8 *slice = NULL;
    if (!indices || !render_read(xip->file, xip->data_start + ib.offset + first * 2, indices, count * 2)) goto done;

    u8 vb_header[8];
    if (!render_read(xip->file, xip->data_start + vb.offset, vb_header, 8)) goto done;
    u32 vertices = get32(vb_header);
    if (!vertices || vb.size < 8) goto done;
    u32 stride = (vb.size - 8) / vertices;
    if (stride < 12) goto done;
    u32 lo = 0xFFFF, hi = 0;
    for (u32 i = 0; i < count; i++) {
        if (indices[i] < lo) lo = indices[i];
        if (indices[i] > hi) hi = indices[i];
    }
    if (hi >= vertices || (hi - lo + 1) * stride > MAX_SLICE) goto done;
    slice = render_alloc((hi - lo + 1) * stride);
    if (!slice || !render_read(xip->file, xip->data_start + vb.offset + 8 + lo * stride, slice, (hi - lo + 1) * stride))
        goto done;
    out = render_alloc(count * 3 * sizeof(float));
    if (!out) goto done;
    for (u32 i = 0; i < count; i++) {
        const u8 *v = slice + (indices[i] - lo) * stride;
        for (int k = 0; k < 3; k++) {
            u32 bits = get32(v + k * 4);
            __builtin_memcpy(&out[i * 3 + k], &bits, 4);
        }
    }
    if (normals && stride >= 16 && (*normals = render_alloc(count * 3 * sizeof(float))) != NULL)
        for (u32 i = 0; i < count; i++) {
            u32 n = get32(slice + (indices[i] - lo) * stride + 12);
            (*normals)[i * 3] = unpack(n, 11);
            (*normals)[i * 3 + 1] = unpack(n >> 11, 11);
            (*normals)[i * 3 + 2] = unpack(n >> 22, 10);
        }
    if (uvs && stride >= 24 && (*uvs = render_alloc(count * 2 * sizeof(float))) != NULL)
        for (u32 i = 0; i < count; i++) {
            const u8 *v = slice + (indices[i] - lo) * stride + 16;
            for (int k = 0; k < 2; k++) {
                u32 bits = get32(v + k * 4);
                __builtin_memcpy(&(*uvs)[i * 2 + k], &bits, 4);
            }
        }
    *triangles = mesh.size;
done:
    if (indices) render_free(indices);
    if (slice) render_free(slice);
    return out;
}
