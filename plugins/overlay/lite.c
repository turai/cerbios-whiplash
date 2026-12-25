// lite.c: the low-memory menu's look (overlay.h). The pictures stay on the
// disk and are read a piece at a time; in memory are only the read buffer and
// the samples of the text being drawn.
#include "overlay.h"
#include "render.h"

struct Lite {
    HANDLE file;
    LiteHead head;
    Placement place;    // the frame's camera to the screen, as view.c's
    const Screen *to;
    int x, y;           // the target's corner on the screen
    int onto;
    float shift[2];
    u8 *cover;          // the target's samples, 4 across and 2 down in each pixel
    u32 cover_bytes;
    u32 argb;           // their colour
    int box[4];         // the pixels with samples set: x0 y0 x1 y1 (empty: x0 >= x1)
    u8 *buffer;
};

void lite_path(char *path, u32 width, u32 height)
{
    const char *dir = "\\Device\\Harddisk0\\Partition1\\Cerbios\\overlay\\lite-", *ext = ".ovl";
    u32 n = 0, size[2] = { width, height };
    while (*dir) path[n++] = *dir++;
    for (int k = 0; k < 2; k++) {
        char digits[8];
        int d = 0;
        do digits[d++] = (char)('0' + size[k] % 10); while ((size[k] /= 10) && d < 8);
        while (d) path[n++] = digits[--d];
        if (!k) path[n++] = 'x';
    }
    while (*ext) path[n++] = *ext++;
    path[n] = 0;
}

bool lite_head(HANDLE file, LiteHead *h, u32 width, u32 height)
{
    char path[96];
    lite_path(path, width, height);
    HANDLE own = file ? NULL : file_open(path);
    bool ok = (file || own) && file_read(file ? file : own, 0, h, sizeof *h);
    file_close(own);
    ok = ok && h->magic == LITE_MAGIC && h->version == LITE_VERSION && h->width == width && h->height == height &&
         h->slot_count && h->slot_count <= VIEW_SLOTS && h->pictures[LITE_FRAME].w;
    for (u32 i = 0; ok && i < LITE_PICTURES; i++) {
        const LitePicture *p = &h->pictures[i];
        ok = p->w <= width && p->h <= height && p->x <= width - p->w && p->y <= height - p->h && p->w * 4 <= LITE_BUFFER;
    }
    return ok;
}

Lite *lite_open(const Screen *screen)
{
    char path[96];
    Lite *l = ExAllocatePool(sizeof(Lite));
    if (!l) return NULL;
    *l = (Lite){ 0 };
    lite_path(path, screen->width, screen->height);
    l->file = file_open(path);
    l->buffer = ExAllocatePool(LITE_BUFFER);
    l->place = cache_layout(screen->width, screen->height).frame;
    l->onto = -1;
    if (l->file && l->buffer && lite_head(l->file, &l->head, screen->width, screen->height)) return l;
    note("no menu pictures for %ux%u%s", screen->width, screen->height, l->buffer ? "" : " (no memory)");
    lite_close(l);
    return NULL;
}

void lite_close(Lite *l)
{
    if (!l) return;
    file_close(l->file);
    if (l->buffer) ExFreePool(l->buffer);
    if (l->cover) ExFreePool(l->cover);
    ExFreePool(l);
}

const LiteHead *lite_info(const Lite *l) { return &l->head; }

u32 lite_icon(const Lite *l, u32 kind)
{
    return LITE_ICON + (kind < LITE_PICTURES - LITE_ICON && l->head.pictures[LITE_ICON + kind].w ? kind : OVERLAY_ICON_ORB);
}

void lite_target(Lite *l, const Screen *to, int x, int y)
{
    l->to = to, l->x = x, l->y = y, l->onto = -1;
    l->box[0] = l->box[1] = 1 << 20, l->box[2] = l->box[3] = 0;
}

bool lite_picture(Lite *l, u32 index)
{
    lite_flush(l);
    const LitePicture *p = &l->head.pictures[index];
    int x0 = (int)p->x - l->x, y0 = (int)p->y - l->y, x1 = x0 + (int)p->w, y1 = y0 + (int)p->h;
    int from = x0 < 0 ? 0 : x0, top = y0 < 0 ? 0 : y0;
    if (x1 > (int)l->to->width) x1 = l->to->width;
    if (y1 > (int)l->to->height) y1 = l->to->height;
    if (!p->w || from >= x1 || top >= y1) return true;
    u32 line = p->w * 4, lines = LITE_BUFFER / line;
    for (int y = top; y < y1;) {
        u32 n = (u32)(y1 - y) < lines ? (u32)(y1 - y) : lines;
        if (!file_read(l->file, p->offset + (y - y0) * line, l->buffer, n * line)) return false;
        for (u32 i = 0; i < n; i++, y++)
            screen_over(l->to, from, y, (const u32 *)(l->buffer + i * line) + (from - x0), x1 - from);
    }
    return true;
}

// --- where things land (as view.c's onto_face and view_onto_at) ---------------------

void lite_onto(Lite *l, int slot)
{
    l->onto = slot >= 0 && (u32)slot < l->head.slot_count ? slot : -1;
    l->shift[0] = l->shift[1] = 0;
}

void lite_onto_at(Lite *l, int slot, float x, float y)
{
    lite_onto(l, slot);
    if (l->onto < 0) return;
    const LiteSlot *s = &l->head.slots[l->onto];
    const Placement *pl = &l->place;
    const float *a = s->across, *b = s->down;
    float c[3] = { -((x - pl->x0) / pl->sx - 640) / s->focal, -(480 - (y - pl->y0) / pl->sy) / s->focal, 1 };
    float r[3] = { -s->origin[0], -s->origin[1], -s->origin[2] };
#define DET3(p, q, w) (p[0] * (q[1] * w[2] - q[2] * w[1]) - q[0] * (p[1] * w[2] - p[2] * w[1]) + w[0] * (p[1] * q[2] - p[2] * q[1]))
    float det = DET3(a, b, c);
    if (det > -1e-9f && det < 1e-9f) return;
    float u = DET3(r, b, c) / det, t = DET3(a, r, c) / det;
#undef DET3
    l->shift[0] = s->x0 + u * (s->x1 - s->x0) - x, l->shift[1] = s->y - s->h / 2 + t * s->h - y;
}

void lite_point(const Lite *l, float *p)
{
    if (l->onto < 0) return;
    const LiteSlot *s = &l->head.slots[l->onto];
    const Placement *pl = &l->place;
    float u = (p[0] + l->shift[0] - s->x0) / (s->x1 - s->x0), t = (p[1] + l->shift[1] - (s->y - s->h / 2)) / s->h, c[3];
    for (int k = 0; k < 3; k++) c[k] = s->origin[k] + u * s->across[k] + t * s->down[k];
    float f = s->focal / (c[2] < -0.05f ? -c[2] : 0.05f);
    p[0] = pl->x0 + pl->sx * (640 + c[0] * f), p[1] = pl->y0 + pl->sy * (480 - c[1] * f);
}

bool lite_hidden(const Lite *l, float x0, float y0, float x1, float y1)
{
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < 4; i++) {
        float p[2] = { i & 1 ? x1 : x0, i & 2 ? y1 : y0 };
        lite_point(l, p);
        if (p[1] < lo) lo = p[1];
        if (p[1] > hi) hi = p[1];
    }
    return hi < l->y || lo > l->y + (int)l->to->height;
}

// --- shapes with smooth edges --------------------------------------------------------

void lite_flush(Lite *l)
{
    int *b = l->box;
    for (int y = b[1]; y < b[3]; y++) {
        u8 *line = l->cover + y * l->to->width + b[0];
        screen_cover(l->to, b[0], y, line, b[2] - b[0], l->argb);
        for (int x = b[0]; x < b[2]; x++) *line++ = 0;
    }
    b[0] = b[1] = 1 << 20, b[2] = b[3] = 0;
}

static int up(float v)
{
    int i = (int)v;
    return i < v ? i + 1 : i;
}

// The samples of a target of so many pixels; larger ones ask again. False: no memory.
bool lite_reserve(Lite *l, u32 pixels)
{
    if (l->cover_bytes >= pixels) return true;
    if (l->cover) ExFreePool(l->cover);
    l->cover = ExAllocatePool(pixels);
    l->cover_bytes = l->cover ? pixels : 0;
    for (u32 i = 0; i < l->cover_bytes; i++) l->cover[i] = 0;
    return l->cover != NULL;
}

// Triangles of one colour are gathered as samples and blended once together:
// no seams where they meet.
void lite_sink(void *context, const float *a0, const float *b0, const float *c0, u32 argb)
{
    Lite *l = context;
    float p[3][2] = { { a0[0], a0[1] }, { b0[0], b0[1] }, { c0[0], c0[1] } };
    int width = l->to->width, height = l->to->height;
    if (!lite_reserve(l, width * height)) return;
    if (argb != l->argb) lite_flush(l), l->argb = argb;
    for (int i = 0; i < 3; i++) {  // to samples
        lite_point(l, p[i]);
        p[i][0] = (p[i][0] - l->x) * 4, p[i][1] = (p[i][1] - l->y) * 2;
    }
    const float *a = p[0], *b = p[1], *c = p[2], *t;
    if (b[1] < a[1]) t = a, a = b, b = t;
    if (c[1] < b[1]) t = b, b = c, c = t;
    if (b[1] < a[1]) t = a, a = b, b = t;
    if (c[1] <= 0 || a[1] >= height * 2 || c[1] <= a[1]) return;
    int y0 = a[1] < 0.5f ? 0 : up(a[1] - 0.5f), y1 = c[1] < 0.5f ? 0 : up(c[1] - 0.5f);
    if (y1 > height * 2) y1 = height * 2;
    for (int y = y0; y < y1; y++) {
        float cy = y + 0.5f;
        float x0 = a[0] + (c[0] - a[0]) * (cy - a[1]) / (c[1] - a[1]);
        float x1 = cy < b[1] ? a[0] + (b[0] - a[0]) * (cy - a[1]) / (b[1] - a[1])
                 : c[1] > b[1] ? b[0] + (c[0] - b[0]) * (cy - b[1]) / (c[1] - b[1]) : b[0];
        if (x1 < x0) { float s = x0; x0 = x1, x1 = s; }
        int from = x0 < 0.5f ? 0 : up(x0 - 0.5f), to = x1 < 0.5f ? 0 : up(x1 - 0.5f);
        if (to > width * 4) to = width * 4;
        if (from >= to) continue;
        u8 *line = l->cover + y / 2 * width;
        int down = y & 1 ? 4 : 0;
        for (int x = from; x < to; x++) line[x >> 2] |= 1 << ((x & 3) + down);
        if (from >> 2 < l->box[0]) l->box[0] = from >> 2;
        if ((to + 3) >> 2 > l->box[2]) l->box[2] = (to + 3) >> 2;
        if (y / 2 < l->box[1]) l->box[1] = y / 2;
        if (y / 2 + 1 > l->box[3]) l->box[3] = y / 2 + 1;
    }
}
