// raster.c: materials, projection and a software rasteriser for the cache.
//
// The dash colours a surface by how much it faces the camera: the rim colour
// edge-on, the face colour head-on (its vertex shader: c15 + c16 * |N.V|).
// Here that is done per triangle, with the falloff (|N.V|^1.5) of the
// approved mockup. Triangles are drawn back to front with straight alpha
// into a premultiplied target.
#include "render.h"

// The colours xboxdash.xbe builds its materials with (+0x0C rim, +0x10 face),
// except PanelBacking_01, InnerWall_01 and MainMenuOrb, which the dash
// textures or fades: tuned by eye against it.
static const Material materials[] = {
    { "FlatSurfaces", 0xC0F3FF6Bu, 0x0014C000u },
    { "Tubes", 0xD7F2FA99u, 0x25076800u },
    { "Cell_Light", 0x33BFFF6Bu, 0x0000FF12u },
    { "FlatSrfc/PodParts", 0x33BFFF6Bu, 0x0000FF12u },
    { "MenuCell", 0xC0F3FF6Bu, 0x0014C000u },
    { "PanelBacking_01", 0xC8001400u, 0xC8002800u },
    { "InnerWall_01", 0x26F3FF6Bu, 0x0328D414u },
    { "MainMenuOrb", 0x60F3FF6Bu, 0x0014C000u },
    { "GameHilite", 0xFFE6FF82u, 0xFFB4E632u },  // the selected menu button (the dash textures it): by eye
};
static const Material unknown = { "", 0xFF96E63Cu, 0xFF146400u };

static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

const Material *material_find(const char *name)
{
    for (u32 i = 0; i < sizeof materials / sizeof *materials; i++) {
        const char *a = materials[i].name, *b = name;
        while (*a && lower(*a) == lower(*b)) a++, b++;
        if (!*a && !*b) return &materials[i];
    }
    return &unknown;
}

static u32 mix(u32 rim, u32 face, float t)
{
    u32 out = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        float a = (float)(rim >> shift & 255), b = (float)(face >> shift & 255);
        // + 1.5 * 2^23 rounds to an integer in the low mantissa bits (no x87
        // conversion, which reloads the control word every time)
        union { float f; u32 u; } v = { a + (b - a) * t + 12582912.0f };
        out |= ((v.u - 0x4B400000u) & 255) << shift;
    }
    return out;
}

void batch_add(Batch *batch, const Camera *camera, const Placement *place, const Mat *transform, const float *mesh,
               u32 triangles, const Material *material)
{
    // View = inverse(T(position) * R(axis, angle)): transpose the rotation.
    Mat rotation = mat_rotation(camera->axis[0], camera->axis[1], camera->axis[2], camera->angle), view;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) view.m[i][j] = rotation.m[j][i];
        view.m[i][3] = -(view.m[i][0] * camera->position[0] + view.m[i][1] * camera->position[1] +
                         view.m[i][2] * camera->position[2]);
    }
    Mat mv = mat_mul(&view, transform);
    float half = camera->fov / 2, focal = 480 * r_cos(half) / r_sin(half);  // 1280x960 design render

    for (u32 k = 0; k < triangles && batch->count < batch->capacity; k++) {
        float p[3][3];
        bool behind = false;
        for (int v = 0; v < 3; v++) {
            mat_apply(&mv, &mesh[k * 9 + v * 3], p[v]);
            if (p[v][2] > -0.05f) behind = true;
        }
        if (behind) continue;
        float u[3], w[3], n[3], c[3];
        for (int i = 0; i < 3; i++) u[i] = p[1][i] - p[0][i], w[i] = p[2][i] - p[0][i], c[i] = (p[0][i] + p[1][i] + p[2][i]) / 3;
        n[0] = u[1] * w[2] - u[2] * w[1], n[1] = u[2] * w[0] - u[0] * w[2], n[2] = u[0] * w[1] - u[1] * w[0];
        float nl = r_sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]), cl = r_sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
        if (nl == 0 || cl == 0) continue;
        float facing = (n[0] * c[0] + n[1] * c[1] + n[2] * c[2]) / (nl * cl);
        if (facing < 0) facing = -facing;
        Tri *t = &batch->tris[batch->count++];
        t->argb = mix(material->rim, material->face, facing * r_sqrt(facing));
        t->depth = c[2];
        for (int v = 0; v < 3; v++) {
            float f = focal / -p[v][2], x = 640 + f * p[v][0], y = 480 - f * p[v][1];
            t->p[v][0] = place->x0 + place->sx * x;
            t->p[v][1] = place->y0 + place->sy * y;
        }
    }
}

// Heap sort by depth, most negative (farthest) first; no recursion, no extra memory.
static void sift(Tri *t, u32 root, u32 n)
{
    for (;;) {
        u32 child = root * 2 + 1;
        if (child >= n) return;
        if (child + 1 < n && t[child + 1].depth > t[child].depth) child++;
        if (t[root].depth >= t[child].depth) return;
        Tri swap = t[root];
        t[root] = t[child];
        t[child] = swap;
        root = child;
    }
}

void batch_sort(Batch *batch)
{
    Tri *t = batch->tris;
    u32 n = batch->count;
    for (u32 i = n / 2; i-- > 0;) sift(t, i, n);
    for (u32 end = n; end > 1; end--) {
        Tri swap = t[0];
        t[0] = t[end - 1];
        t[end - 1] = swap;
        sift(t, 0, end - 1);
    }
}

void band_clear(Band *band)
{
    for (u32 i = 0; i < band->width * band->height; i++) band->pixels[i] = 0;
}

// Straight-alpha colour over a premultiplied pixel.
static inline u32 over(u32 dst, u32 argb, u32 coverage)
{
    u32 a = (argb >> 24) * coverage / 255;
    if (!a) return dst;
    u32 na = 255 - a, out = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        u32 s = argb >> shift & 255, d = dst >> shift & 255;
        out |= ((s * a + d * na + 127) / 255) << shift;
    }
    u32 da = dst >> 24;
    return out | (a + (da * na + 127) / 255) << 24;
}

static void triangle(Band *band, const Tri *t)
{
    const float *a = t->p[0], *b = t->p[1], *c = t->p[2];
    float minx = a[0], maxx = a[0], miny = a[1], maxy = a[1];
    for (int i = 1; i < 3; i++) {
        if (t->p[i][0] < minx) minx = t->p[i][0];
        if (t->p[i][0] > maxx) maxx = t->p[i][0];
        if (t->p[i][1] < miny) miny = t->p[i][1];
        if (t->p[i][1] > maxy) maxy = t->p[i][1];
    }
    int y0 = (int)miny, y1 = (int)maxy + 1, x0 = (int)minx, x1 = (int)maxx + 1;
    if (y0 < (int)band->y0) y0 = band->y0;
    if (y1 > (int)(band->y0 + band->height)) y1 = band->y0 + band->height;
    if (x0 < 0) x0 = 0;
    if (x1 > (int)band->width) x1 = band->width;
    if (y0 >= y1 || x0 >= x1) return;
    float area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
    if (area == 0) return;
    float sign = area > 0 ? 1 : -1;
    for (int y = y0; y < y1; y++) {
        float py = y + 0.5f;
        u32 *row = band->pixels + (y - band->y0) * band->width;
        for (int x = x0; x < x1; x++) {
            float px = x + 0.5f;
            if (((b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0])) * sign < 0) continue;
            if (((c[0] - b[0]) * (py - b[1]) - (c[1] - b[1]) * (px - b[0])) * sign < 0) continue;
            if (((a[0] - c[0]) * (py - c[1]) - (a[1] - c[1]) * (px - c[0])) * sign < 0) continue;
            row[x] = over(row[x], t->argb, 255);
        }
    }
}

void band_draw(Band *band, const Batch *batch)
{
    for (u32 i = 0; i < batch->count; i++) triangle(band, &batch->tris[i]);
}

static u32 morton(u32 x, u32 y)
{
    u32 r = 0;
    for (int i = 0; i < 12; i++) r |= (x >> i & 1) << (2 * i) | (y >> i & 1) << (2 * i + 1);
    return r;
}

void band_sprite(Band *band, const u8 *texels, u32 size, float cx, float cy, float r, float u0, float u1, bool mirror)
{
    int y0 = (int)(cy - r), y1 = (int)(cy + r) + 1;
    if (y0 < (int)band->y0) y0 = band->y0;
    if (y1 > (int)(band->y0 + band->height)) y1 = band->y0 + band->height;
    float edge = r * 0.06f;  // soft rim, as the mockup's blurred disc mask
    for (int y = y0; y < y1; y++) {
        u32 *row = band->pixels + (y - band->y0) * band->width;
        for (int x = (int)(cx - r); x <= (int)(cx + r) + 1; x++) {
            if (x < 0 || x >= (int)band->width) continue;
            float dx = x + 0.5f - cx, dy = y + 0.5f - cy, d = r_sqrt(dx * dx + dy * dy);
            if (d >= r) continue;
            u32 coverage = d > r - edge ? (u32)(255 * (r - d) / edge) : 255;
            float fx = (mirror ? -dx : dx) / (2 * r) + 0.5f, fy = dy / (2 * r) + 0.5f;
            u32 tx = (u32)((u0 + fx * (u1 - u0)) * size), ty = (u32)((u0 + fy * (u1 - u0)) * size);
            if (tx >= size || ty >= size) continue;
            const u8 *t = texels + morton(tx, ty) * 4;  // B G R A
            u32 argb = (u32)t[3] << 24 | (u32)t[2] << 16 | (u32)t[1] << 8 | t[0];
            row[x] = over(row[x], argb, coverage);
        }
    }
}
