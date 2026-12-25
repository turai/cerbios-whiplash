// cache.c: renders the backdrop (orb behind the settings frame, both from
// the dash's own scenes) for one screen size and writes it run-length coded.
//
// Layout (the approved mockup): designed on a 1280x960
// render of each scene. The frame is settings3's home panel seen from
// theSettingsViewpoint, mirrored. The orb is mainmenu5's, seen from
// theMainMenuViewpoint, mirrored and moved so its centre (394,420) lands at
// (960,430) at 0.95 scale, with the xbox4 sprite in its middle. The design
// is scaled to the screen height and centred.
#include "render.h"

#define BAND_ROWS 32
#define OUT_BUFFER 65536

const Camera frame_camera = { { 123.3f, -0.918f, -152.6f }, { 0.1303f, -0.9914f, -0.007829f }, -0.1211f, 1.287f };
const Camera orb_camera = { { 11.18f, -32.3f, 174.3f }, { -0.1774f, -0.9835f, -0.03625f }, -0.04544f, 1.3f };
// The panel, and the wires of the A and B pods under it (the pods
// themselves are drawn face-on by view.c, as the dash shows them)
const char *const frame_meshes[] = { "S_Home_panel",    "S_Home_tube",   "S_Home_Arm",   "MU_select_probe",
                                     "MU_select_tube",  "MU_back_probe", "MU_back_tube", NULL };
const char *const orb_meshes[] = { "Main_memory_pod", "Main_pod_backing", "podsupport_", "OrbCell", NULL };

typedef struct Collect {
    const Xip *xip;
    const char *const *prefixes;
    const Camera *camera;
    Placement place;
    Batch *batch;  // NULL: only count triangles
    u32 triangles;
} Collect;

static bool starts(const char *s, const char *prefix)
{
    while (*prefix && *s == *prefix) s++, prefix++;
    return !*prefix;
}

static void collect(void *context, const Mat *transform, const char *material, const char *mesh)
{
    Collect *c = context;
    bool wanted = false;
    for (const char *const *p = c->prefixes; *p; p++) wanted |= starts(mesh, *p);
    if (!wanted) return;
    if (!c->batch) {
        XipEntry e;
        if (xip_find(c->xip, mesh, &e)) c->triangles += e.size;
        return;
    }
    u32 triangles;
    float *positions = xip_mesh(c->xip, mesh, &triangles, NULL);
#ifdef CACHE_TRACE
    CACHE_TRACE(mesh, material, positions ? triangles : 0);
#endif
    if (!positions) return;
    batch_add(c->batch, c->camera, &c->place, transform, positions, triangles, material_find(material));
    render_free(positions);
}

// Count the scene's triangles, then project them into a new batch (sorted).
bool scene_batch(const Xip *xip, const char *const *prefixes, const Camera *camera, const Placement *place,
                        Batch *batch)
{
    batch->tris = NULL;
    batch->count = batch->capacity = 0;
    char *text = xip_load(xip, "default.xap", NULL);
    if (!text) return false;
    Collect c = { xip, prefixes, camera, *place, NULL, 0 };
    bool ok = scene_walk(text, collect, &c) && c.triangles;
    if (ok) {
        batch->tris = render_alloc(c.triangles * sizeof(Tri));
        ok = batch->tris != NULL;
    }
    if (ok) {
        batch->capacity = c.triangles;
        c.batch = batch;
        ok = scene_walk(text, collect, &c);
        batch_sort(batch);
    }
    render_free(text);
    return ok;
}

typedef struct Out {
    void *file;
    u8 *buffer;
    u32 used;
    bool ok;
} Out;

static void emit(Out *out, const void *data, u32 length)
{
    const u8 *p = data;
    while (length && out->ok) {
        u32 n = OUT_BUFFER - out->used < length ? OUT_BUFFER - out->used : length;
        for (u32 i = 0; i < n; i++) out->buffer[out->used + i] = p[i];
        out->used += n, p += n, length -= n;
        if (out->used == OUT_BUFFER) out->ok = render_write(out->file, out->buffer, out->used), out->used = 0;
    }
}

static void emit_row(Out *out, const u32 *row, u32 width)
{
    u16 runs = 0;
    for (u32 x = 0; x < width;) {
        if (!(row[x] >> 24)) { x++; continue; }
        while (x < width && row[x] >> 24) x++;
        runs++;
    }
    emit(out, &runs, 2);
    for (u32 x = 0; x < width;) {
        if (!(row[x] >> 24)) { x++; continue; }
        u32 start = x;
        while (x < width && row[x] >> 24) x++;
        u16 head[2] = { (u16)start, (u16)(x - start) };
        emit(out, head, 4);
        emit(out, row + start, (x - start) * 4);
    }
}

Layout cache_layout(u32 width, u32 height)
{
    float s = height / 960.0f, ox = (width - 1280 * s) / 2;
    Layout l = { { ox + 1280 * s, -s, 0, s },
                 { ox + s * (960 + 0.95f * 394), -0.95f * s, s * (430 - 0.95f * 420), 0.95f * s },
                 ox + 960 * s, 430 * s, 165 * 0.95f * s, 0.166f, 0.813f };
    return l;
}

bool cache_build(void *settings3, void *mainmenu5, void *file, u32 width, u32 height)
{
    Layout layout = cache_layout(width, height);
    Placement frame_place = layout.frame, orb_place = layout.orb;

    Xip frame_xip, orb_xip;
    Batch frame = { 0 }, orb = { 0 };
    u8 *sprite = NULL;
    Band band = { NULL, width, 0, BAND_ROWS };
    Out out = { file, NULL, 0, true };
    bool frame_open = xip_open(&frame_xip, settings3), orb_open = xip_open(&orb_xip, mainmenu5);
    bool ok = frame_open && orb_open && scene_batch(&orb_xip, orb_meshes, &orb_camera, &orb_place, &orb) &&
              scene_batch(&frame_xip, frame_meshes, &frame_camera, &frame_place, &frame);
    u32 sprite_size = 0;
    if (ok) {
        u32 size;
        sprite = (u8 *)xip_load(&orb_xip, "xbox4.xbx", &size);  // XPR0: 0x800 header, 256x256 A8R8G8B8 swizzled
        if (sprite && size >= 0x800 + 256 * 256 * 4) sprite_size = 256;
        band.pixels = render_alloc(width * BAND_ROWS * 4);
        out.buffer = render_alloc(OUT_BUFFER);
        ok = band.pixels && out.buffer;
    }
    if (ok) {
        u32 header[3] = { 0x3143564F, width, height };  // "OVC1"
        emit(&out, header, sizeof header);
        for (u32 y = 0; y < height && out.ok; y += BAND_ROWS) {
            band.y0 = y;
            band.height = height - y < BAND_ROWS ? height - y : BAND_ROWS;
            band_clear(&band);
            band_draw(&band, &orb);
            if (sprite_size)
                band_sprite(&band, sprite + 0x800, sprite_size, layout.sprite_x, layout.sprite_y, layout.sprite_r,
                            layout.sprite_u0, layout.sprite_u1, true);
            band_draw(&band, &frame);
            for (u32 r = 0; r < band.height; r++) emit_row(&out, band.pixels + r * width, width);
        }
        if (out.ok && out.used) out.ok = render_write(file, out.buffer, out.used);
        ok = out.ok;
    }
    if (out.buffer) render_free(out.buffer);
    if (band.pixels) render_free(band.pixels);
    if (sprite) render_free(sprite);
    if (frame.tris) render_free(frame.tris);
    if (orb.tris) render_free(orb.tris);
    if (frame_open) xip_close(&frame_xip);
    if (orb_open) xip_close(&orb_xip);
    return ok;
}
