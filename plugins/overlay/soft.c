// soft.c: the calls of gpu.dll (../gpu/api.h) done by the CPU, into ordinary
// memory. Not for frames: view.c draws the low-memory menu's pictures with it
// once, on the dashboard (view_bake), so they look as the GPU view does.
//
// Addresses are pointers here. Blending onto a surface keeps its alpha right
// for a layer: SRC_ALPHA counts as ONE for the alpha itself.
#include "overlay.h"

typedef struct Corner { float x, y, s, t; u32 argb; } Corner;

static struct {
    u32 *pixels;
    u32 stride, width, height;  // stride in pixels
    int clip[4];
    u32 clear;
    bool blend, textured, straight;  // straight: source times its alpha
    bool add;                        // onto it as it is (ONE), else what the source leaves
    const GPU_TEXTURE *texture;
    Corner at, corner[4];
    u32 corners, mode;
    float scale, dx, dy;
    const u8 *positions, *colors;
    u32 position_stride, color_stride;
    u32 drawn;
} g;

static bool (*stop_asked)(void);
static bool stopped;

static bool stop(void)
{
    if (!stopped && stop_asked && stop_asked()) stopped = true;
    return stopped;
}

static bool begin_frame(const GPU_SURFACE *target)
{
    if (stop() || target->bpp != 32) return false;
    g.pixels = (u32 *)target->address, g.stride = target->pitch / 4, g.width = target->width, g.height = target->height;
    g.clip[0] = g.clip[1] = 0, g.clip[2] = (int)g.width, g.clip[3] = (int)g.height;
    g.clear = 0, g.blend = g.textured = g.straight = g.add = false;
    g.texture = NULL, g.corners = 0, g.scale = 1, g.dx = g.dy = 0;
    g.positions = g.colors = NULL;
    return true;
}
static bool end_frame(void) { return !stop(); }

static void clear_color(float r, float green, float b, float a)
{
    g.clear = (u32)(a * 255) << 24 | (u32)(r * 255) << 16 | (u32)(green * 255) << 8 | (u32)(b * 255);
}
static void scissor(int x, int y, int w, int h)
{
    g.clip[0] = x < 0 ? 0 : x, g.clip[1] = y < 0 ? 0 : y;
    g.clip[2] = x + w > (int)g.width ? (int)g.width : x + w, g.clip[3] = y + h > (int)g.height ? (int)g.height : y + h;
}
// Only Clear is held to the scissor, as api.h has it.
static void clear(unsigned long mask)
{
    (void)mask;
    for (int y = g.clip[1]; y < g.clip[3]; y++)
        for (int x = g.clip[0]; x < g.clip[2]; x++) g.pixels[y * g.stride + x] = g.clear;
}
static void enable(unsigned long what) { if (what == GPU_BLEND) g.blend = true; else g.textured = true; }
static void disable(unsigned long what) { if (what == GPU_BLEND) g.blend = false; else g.textured = false; }
static void blend_func(unsigned long source, unsigned long destination)
{
    g.straight = source == GPU_SRC_ALPHA, g.add = destination == GPU_ONE;
}

// --- textures ------------------------------------------------------------------

static void *memory(u32 bytes) { return MmAllocateSystemMemory(bytes, PAGE_READWRITE); }

static bool tex_image(GPU_TEXTURE *t, unsigned long format, unsigned long w, unsigned long h, const void *pixels)
{
    u32 pitch = format == GPU_DXT1 ? w * 2 : w * 4, bytes = format == GPU_DXT1 ? w * h / 2 : pitch * h;  // DXT1: a row of blocks
    u32 *to = memory(bytes);
    *t = (GPU_TEXTURE){ to, (u32)to, w, h, pitch, format };
    if (to && pixels)
        for (u32 i = 0; i < bytes / 4; i++) to[i] = ((const u32 *)pixels)[i];
    return to != NULL;
}
static void delete_texture(GPU_TEXTURE *t)
{
    if (t->pixels) MmFreeSystemMemory(t->pixels, 0);
    t->pixels = NULL;
}
static void bind_texture(const GPU_TEXTURE *t) { g.texture = t; }

static u32 expand565(u32 v)
{
    u32 r = v >> 11, green = v >> 5 & 63, b = v & 31;
    return 0xFF000000u | (r << 3 | r >> 2) << 16 | (green << 2 | green >> 4) << 8 | (b << 3 | b >> 2);
}

static u32 dxt1(const GPU_TEXTURE *t, u32 x, u32 y)
{
    const u8 *block = (const u8 *)t->pixels + y / 4 * t->pitch + x / 4 * 8;
    u32 c0 = block[0] | block[1] << 8, c1 = block[2] | block[3] << 8, k = block[4 + (y & 3)] >> 2 * (x & 3) & 3;
    u32 a = expand565(c0), b = expand565(c1), out = 0xFF000000u;
    if (k < 2) return k ? b : a;
    if (c0 <= c1 && k == 3) return 0;
    u32 wa = c0 <= c1 ? 1 : k == 2 ? 2 : 1, wb = c0 <= c1 ? 1 : 3 - wa;
    for (int s = 0; s < 24; s += 8) out |= ((a >> s & 255) * wa + (b >> s & 255) * wb) / (wa + wb) << s;
    return out;
}

static u32 texel(const GPU_TEXTURE *t, int x, int y)
{
    x = x < 0 ? 0 : x >= (int)t->width ? (int)t->width - 1 : x, y = y < 0 ? 0 : y >= (int)t->height ? (int)t->height - 1 : y;
    if (t->format == GPU_DXT1) return dxt1(t, x, y);
    const u32 *p = t->pixels;
    if (t->format != GPU_RGBA8_SWIZZLED) return p[y * t->width + x];
    u32 at = 0;
    for (u32 i = 0; 1u << i < t->width; i++) at |= (x >> i & 1) << 2 * i | (y >> i & 1) << (2 * i + 1);
    return p[at];
}

// Between the four texels around it, 0xAARRGGBB.
static u32 sample(const GPU_TEXTURE *t, float s, float v)
{
    float fx = s * t->width - 0.5f + 16, fy = v * t->height - 0.5f + 16;  // + 16: positive, rounds down
    int x = (int)fx, y = (int)fy;
    u32 u = (u32)((fx - x) * 256), w = (u32)((fy - y) * 256);
    x -= 16, y -= 16;
    u32 a = texel(t, x, y), b = texel(t, x + 1, y), c = texel(t, x, y + 1), d = texel(t, x + 1, y + 1);
    if (!(a | b | c | d)) return 0;
    u32 out = 0;
    for (int k = 0; k < 32; k += 8) {
        u32 top = (a >> k & 255) * (256 - u) + (b >> k & 255) * u, low = (c >> k & 255) * (256 - u) + (d >> k & 255) * u;
        out |= ((top * (256 - w) + low * w + 32768) >> 16) << k;
    }
    return out;
}

// --- triangles -------------------------------------------------------------------

static inline u32 div255(u32 v) { return (v + 128 + ((v + 128) >> 8)) >> 8; }

static inline void plot(u32 *to, u32 argb)
{
    if (!g.blend) { *to = argb; return; }
    u32 a = argb >> 24, left = g.add ? 255 : 255 - a, under = *to, out = 0;
    if (!argb || (g.straight && !a)) return;
    for (int k = 0; k < 32; k += 8) {
        u32 s = argb >> k & 255;
        if (g.straight && k < 24) s = div255(s * a);
        s += div255((under >> k & 255) * left);
        out |= (s > 255 ? 255 : s) << k;
    }
    *to = out;
}

static int up(float v)  // the first whole number at or above v
{
    int i = (int)v;
    return i < v ? i + 1 : i;
}

// Pixels whose centre is inside; on an edge two triangles share, one of them
// has it (each row's ends come from the edges, taken top down).
static void triangle(const Corner *a, const Corner *b, const Corner *c)
{
    const Corner *t;
    if (b->y < a->y || (b->y == a->y && b->x < a->x)) t = a, a = b, b = t;
    if (c->y < b->y || (c->y == b->y && c->x < b->x)) t = b, b = c, c = t;
    if (b->y < a->y || (b->y == a->y && b->x < a->x)) t = a, a = b, b = t;
    float abx = b->x - a->x, aby = b->y - a->y, acx = c->x - a->x, acy = c->y - a->y, area = abx * acy - aby * acx;
    if (area == 0 || acy <= 0) return;
    if (!(++g.drawn & 255) && stop()) return;
    if (stopped) return;

    // each value over the triangle: at a, per pixel across and down
    bool flat = a->argb == b->argb && b->argb == c->argb, textured = g.textured && g.texture && g.texture->pixels;
    float value[6][3];
    for (int k = 0; k < 6; k++) {
        if (k < 4 ? flat : !textured) continue;
        float va, vb, vc;
        if (k < 4) va = a->argb >> 8 * k & 255, vb = b->argb >> 8 * k & 255, vc = c->argb >> 8 * k & 255;
        else if (k == 4) va = a->s, vb = b->s, vc = c->s;
        else va = a->t, vb = b->t, vc = c->t;
        float ub = vb - va, uc = vc - va;
        value[k][0] = va, value[k][1] = (ub * acy - uc * aby) / area, value[k][2] = (uc * abx - ub * acx) / area;
    }
    int y0 = up(a->y - 0.5f), y1 = up(c->y - 0.5f);
    if (a->y < 0.5f) y0 = 0;
    if (y1 > (int)g.height) y1 = g.height;
    float bcy = c->y - b->y;
    for (int y = y0; y < y1; y++) {
        float cy = y + 0.5f;
        float x0 = a->x + acx * ((cy - a->y) / acy);
        float x1 = cy < b->y ? a->x + abx * ((cy - a->y) / aby) : bcy > 0 ? b->x + (c->x - b->x) * ((cy - b->y) / bcy) : b->x;
        if (x1 < x0) { float s = x0; x0 = x1, x1 = s; }
        int from = x0 < 0.5f ? 0 : up(x0 - 0.5f), to = x1 < 0.5f ? 0 : up(x1 - 0.5f);
        if (to > (int)g.width) to = g.width;
        u32 *line = g.pixels + y * g.stride;
        for (int x = from; x < to; x++) {
            float px = x + 0.5f - a->x, py = cy - a->y;
            u32 argb = a->argb;
            if (!flat) {
                argb = 0;
                for (int k = 0; k < 4; k++) {
                    float v = value[k][0] + value[k][1] * px + value[k][2] * py + 0.5f;
                    argb |= (u32)(v < 0 ? 0 : v > 255 ? 255 : (int)v) << 8 * k;
                }
            }
            if (textured) {
                u32 tex = sample(g.texture, value[4][0] + value[4][1] * px + value[4][2] * py,
                                 value[5][0] + value[5][1] * px + value[5][2] * py), out = 0;
                if (argb == 0xFFFFFFFFu) out = tex;
                else for (int k = 0; k < 32; k += 8) out |= div255((tex >> k & 255) * (argb >> k & 255)) << k;
                argb = out;
            }
            plot(&line[x], argb);
        }
    }
}

static void begin(unsigned long mode) { g.mode = mode, g.corners = 0; }
static void end(void) { g.corners = 0; }
static void color4ub(unsigned char r, unsigned char green, unsigned char b, unsigned char a)
{
    g.at.argb = (u32)a << 24 | (u32)r << 16 | (u32)green << 8 | b;
}
static void tex_coord(float s, float t) { g.at.s = s, g.at.t = t; }
static void vertex(float x, float y, float z)
{
    (void)z;
    g.at.x = x * g.scale + g.dx, g.at.y = y * g.scale + g.dy;
    g.corner[g.corners++] = g.at;
    if (g.corners < (g.mode == GPU_QUADS ? 4 : 3)) return;
    triangle(&g.corner[0], &g.corner[1], &g.corner[2]);
    if (g.mode == GPU_QUADS) triangle(&g.corner[0], &g.corner[2], &g.corner[3]);
    g.corners = 0;
}
static void vertex2s(short x4, short y4) { vertex(x4 / 4.0f, y4 / 4.0f, 0); }
static void vertices2s(const unsigned long *xy4, unsigned long count)
{
    for (u32 i = 0; i < count; i++) vertex2s((short)(u16)xy4[i], (short)(xy4[i] >> 16));
}
static void flush(void) { }
static void *alloc_memory(unsigned long bytes, unsigned long *address)
{
    void *p = memory(bytes);
    *address = (unsigned long)p;
    return p;
}
static void free_memory(void *p) { MmFreeSystemMemory(p, 0); }
static void vertex_pointer(unsigned long stride, unsigned long address) { g.positions = (const u8 *)address, g.position_stride = stride; }
static void color_pointer(unsigned long stride, unsigned long address) { g.colors = (const u8 *)address, g.color_stride = stride; }
static void draw_elements(unsigned long mode, unsigned long count, const unsigned short *indices)
{
    begin(mode);
    for (u32 i = 0; i < count; i++) {
        u32 xy = *(const u32 *)(g.positions + indices[i] * g.position_stride);
        if (g.colors) g.at.argb = *(const u32 *)(g.colors + indices[i] * g.color_stride);
        vertex2s((short)(u16)xy, (short)(xy >> 16));
    }
}
static void transform(float scale, float dx, float dy) { g.scale = scale, g.dx = dx, g.dy = dy; }
static bool ready(void) { return true; }

const GPU *soft_gpu(bool (*stop_when)(void))
{
    static const GPU table = {
        .version = GPU_VERSION, .BeginFrame = begin_frame, .EndFrame = end_frame, .ClearColor = clear_color, .Scissor = scissor,
        .Clear = clear, .Enable = enable, .Disable = disable, .BlendFunc = blend_func, .Begin = begin, .End = end,
        .Color4ub = color4ub, .Vertex3f = vertex, .TexImage2D = tex_image, .DeleteTexture = delete_texture,
        .BindTexture = bind_texture, .TexCoord2f = tex_coord, .Vertex2s = vertex2s, .Vertices2s = vertices2s, .Flush = flush,
        .AllocMemory = alloc_memory, .FreeMemory = free_memory, .VertexPointer = vertex_pointer, .ColorPointer = color_pointer,
        .DrawElements = draw_elements, .Transform = transform, .Release = flush, .Ready = ready,
    };
    stop_asked = stop_when, stopped = false;
    return &table;
}
