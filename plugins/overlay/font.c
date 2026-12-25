// font.c: text in the dash's .xtf fonts.
//
// XTF0: u32 glyph count at 0x30, u32 range
// count at 0x34, ranges at 0x38 (u16 first code point, u16 count; glyph
// numbers follow on), then the glyph table, 28 bytes each: 6 floats (the
// fifth is the advance, in font units) and the u32 file offset of the glyph:
// u16 index count, u16 vertex count, u16 indices (triangles), then x,y float
// pairs (y up). The fonts are ~17 MB: only the range table stays in memory,
// each glyph is read when it is drawn.
#include "overlay.h"

#define SCRATCH 16384

static void uncache(Font *font);
#define MAX_RANGES 8192

bool font_open(Font *font, const char *path)
{
    font->file = file_open(path);
    font->ranges = NULL;
    font->scratch = NULL;
    font->cache = NULL;
    if (!font->file) return false;
    u32 header[2];
    if (!file_read(font->file, 0x30, header, 8) || header[1] == 0 || header[1] > MAX_RANGES) goto fail;
    font->range_count = header[1];
    font->table = 0x38 + header[1] * 4;
    font->ranges = ExAllocatePool(header[1] * 4);
    font->scratch = ExAllocatePool(SCRATCH);
    if (!font->ranges || !font->scratch || !file_read(font->file, 0x38, font->ranges, header[1] * 4)) goto fail;
    return true;
fail:
    font_close(font);
    return false;
}

void font_close(Font *font)
{
    uncache(font);
    if (font->ranges) ExFreePool(font->ranges);
    if (font->scratch) ExFreePool(font->scratch);
    file_close(font->file);
    font->ranges = NULL;
    font->scratch = NULL;
    font->file = NULL;
}

// The glyph's table entry (6 floats + offset), false if the font lacks it.
static bool glyph_entry(Font *font, u32 code, float entry[6], u32 *offset)
{
    u32 number = 0;
    for (u32 i = 0; i < font->range_count; i++) {
        u32 first = font->ranges[i] & 0xFFFF, count = font->ranges[i] >> 16;
        if (code >= first && code < first + count) {
            u32 raw[7];
            if (!file_read(font->file, font->table + (number + code - first) * 28, raw, 28)) return false;
            for (int k = 0; k < 6; k++) entry[k] = ((float *)raw)[k];
            *offset = raw[6];
            return true;
        }
        number += count;
    }
    return false;
}

// Text is Windows-1252: these are its characters 0x80 to 0x9F, the rest are
// Unicode's own numbers.
const u16 font_1252[32] = {
    0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
    0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178,
};

// A glyph's triangles: from the cache (font->cache on) or read into scratch.
typedef struct Glyph { float advance; u32 indices, vertices; const u16 *index; const float *vertex; } Glyph;

static bool glyph(Font *font, u32 code, Glyph *g)
{
    if (font->cache && code < 256 && font->cache[code]) {
        const u32 *head = (const u32 *)font->cache[code];
        g->advance = *(const float *)&head[0], g->indices = head[1], g->vertices = head[2];
        g->index = (const u16 *)(head + 3), g->vertex = (const float *)((const u8 *)g->index + g->indices * 2);
        return true;
    }
    float entry[6];
    u32 offset;
    u16 counts[2];
    if (!glyph_entry(font, code >= 0x80 && code < 0xA0 ? font_1252[code - 0x80] : code, entry, &offset) || !file_read(font->file, offset, counts, 4)) return false;
    u32 bytes = counts[0] * 2 + counts[1] * 8;
    if (bytes > SCRATCH || !file_read(font->file, offset + 4, font->scratch, bytes)) return false;
    g->advance = entry[4], g->indices = counts[0], g->vertices = counts[1];
    g->index = (const u16 *)font->scratch, g->vertex = (const float *)(font->scratch + g->indices * 2);
    if (font->cache && code < 256) {
        u32 *copy = ExAllocatePool(12 + ((bytes + 3) & ~3u));
        if (copy) {
            *(float *)&copy[0] = g->advance, copy[1] = g->indices, copy[2] = g->vertices;
            u8 *to = (u8 *)(copy + 3);
            for (u32 i = 0; i < bytes; i++) to[i] = font->scratch[i];
            font->cache[code] = copy;
        }
    }
    return true;
}

void font_cache(Font *font)
{
    if (!font->cache) font->cache = ExAllocatePool(256 * sizeof(void *));
    if (font->cache)
        for (u32 i = 0; i < 256; i++) font->cache[i] = NULL;
}

static void uncache(Font *font)
{
    if (!font->cache) return;
    for (u32 i = 0; i < 256; i++)
        if (font->cache[i]) ExFreePool(font->cache[i]);
    ExFreePool(font->cache);
    font->cache = NULL;
}

#define SPACE 0.3f

float text_width(Font *font, const char *text, float size)
{
    float width = 0;
    Glyph g;
    for (; *text; text++) width += (glyph(font, (u8)*text, &g) ? g.advance : SPACE) * size;
    return width;
}

void text_emit(Font *font, TriSink *sink, void *context, const char *text, float x, float y, float size, u32 argb)
{
    text_emit_xy(font, sink, context, text, x, y, size, size, argb);
}

void text_emit_xy(Font *font, TriSink *sink, void *context, const char *text, float x, float y, float wide, float size,
                  u32 argb)
{
    Glyph g;
    for (; *text; text++) {
        if (!glyph(font, (u8)*text, &g)) {
            x += SPACE * wide;
            continue;
        }
        for (u32 i = 0; i + 2 < g.indices; i += 3) {
            float p[3][2];
            bool bad = false;
            for (int k = 0; k < 3; k++) {
                u32 v = g.index[i + k];
                if (v >= g.vertices) bad = true, v = 0;
                p[k][0] = x + g.vertex[v * 2] * wide;
                p[k][1] = y - g.vertex[v * 2 + 1] * size;
            }
            if (!bad) sink(context, p[0], p[1], p[2], argb);
        }
        x += g.advance * wide;
    }
}

static void screen_sink(void *screen, const float *a, const float *b, const float *c, u32 argb)
{
    screen_triangle(screen, a, b, c, argb);
}

void text_draw(Font *font, const Screen *screen, const char *text, float x, float y, float size, u32 argb)
{
    text_emit(font, screen_sink, (void *)screen, text, x, y, size, argb);
}

void text_draw_xy(Font *font, const Screen *screen, const char *text, float x, float y, float wide, float size, u32 argb)
{
    text_emit_xy(font, screen_sink, (void *)screen, text, x, y, wide, size, argb);
}
