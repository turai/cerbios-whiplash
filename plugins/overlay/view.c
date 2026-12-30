// view.c: the overlay drawn by gpu.dll, every frame (OVERLAY_GPU = True).
//
// At open, the dimmed picture of the paused title becomes a half-size 16-bit
// texture, the frame's triangles are made once (as for the cache), and the
// orb's scene is kept parsed with its meshes in memory. Each frame then
// draws, into the buffer not on screen: the background, the orb with its
// spinners turned for the time, the xbox sprite, the frame, and whatever
// the menu paints through view_sink(); then shows that buffer. The title's
// own front buffer is one of the two buffers; at close the display goes
// back to it (the title draws its next frame there or in its other buffer).
#include "overlay.h"
#include "render.h"

#define MAX_MESHES 48
#define PI 3.14159265f

// A mesh with its shared corners merged (same position and normal): each
// vertex is computed once per frame (a corner is in ~6 triangles).
// vertices: x y z and the normal's, 6 floats each; index: 3 per triangle.
typedef struct Mesh { char name[48]; float *vertices; u16 *index; u32 triangles, vertex_count; } Mesh;
typedef struct Palette { const Material *material; u32 argb[256]; } Palette;  // side to front, by facing
#define MAX_PALETTES 16
// A shape of the orb (a mesh where the scene puts it), in scene order. Its
// vertices for the GPU are at base in each half of View.vram (x | y << 16 in
// quarter pixels, then the colour); written: the halves that hold them for
// transform.
// role: the holder arms and their ring are not drawn (the user's call: not
// with the pods turning, nor around an icon, tried 2026-12-20).
enum { PART_ORB, PART_ARM };
typedef struct Instance { Mat transform; const u32 *colors; u32 mesh, base; u8 written, role; bool valid; } Instance;
#define MAX_INSTANCES 64

#define VIEW_CACHE_DIR "\\Device\\Harddisk0\\Partition1\\Cerbios\\overlay"

// A built-in icon (OVERLAY_ICON_*): a few meshes of the dash's, each with its
// colours, centred and scaled to a unit sphere, turned in front of a camera
// of our own and fitted to the orb's box. Loaded when first shown, kept
// until the view closes. Vertices for the GPU as the orb's, in two halves.
#define ICON_PARTS 4
typedef struct IconSpec {
    const char *xip;
    struct { const char *mesh; Material colors; } parts[ICON_PARTS];
    float base[4];      // axis-angle: the mesh turned to face us
    float tilt, rpm;    // towards us (radians), turns a minute about the upright
    bool placed;        // each part where the scene (default.xap) puts it; base then turns the scene to the dash's camera
    const char *file;   // instead of xip: a mesh of our own, ready made (host/padmodel.py)
} IconSpec;
// The dash's see-through look for every icon but the orb: edges bright and
// solid, faces that look at us nearly clear (tuned by eye in xemu).
#define GLASS { "", 0xF0F0FFF0u, 0x40A0D8A0u }
// Metal_Chrome: the dash's is 0x00E5E5E5 edge-on, 0xFFE5E5E5 head-on; a
// little solid at the rim so the cable's sides stay (by eye).
#define CHROME { "", 0x60E5E5E5u, 0xFFE5E5E5u }
// The power button: chrome in layers over each other, so thinner; its sign
// solid, its sides dark (by eye, from a picture of the dash).
#define MILK { "", 0x00E5E5E5u, 0x88DCE8DCu }
#define SIGN { "", 0xE0406040u, 0xFFFFFFFFu }
static const IconSpec icon_specs[] = {
    [OVERLAY_ICON_CONSOLE] = { "settings3.xip", { { "console-FACES.xm", GLASS } }, { 0, 1, 0, 0 }, 0.35f, 1.5f },
    [OVERLAY_ICON_DISC] = { "music2.xip", { { "MU_cd_01-FACES.xm", GLASS } }, { 1, 0, 0, PI / 2 }, 0.5f, 1.5f },
    [OVERLAY_ICON_INSIGNIA] = { "settings3.xip",
                                { { "Iback.xm", GLASS }, { "Itraces.xm", GLASS }, { "Iring.xm", GLASS }, { "Ieye.xm", GLASS } },
                                { 1, 0, 0, PI / 2 }, 0.2f, 1.5f },
    // the frame camera's turn undone: as the dash's settings show it
    [OVERLAY_ICON_NETWORK] = { "settings3.xip", { { "Loft33-FACES.xm", CHROME }, { "Box01-FACES.xm", CHROME } },
                               { 0.1303f, -0.9914f, -0.007829f, 0.1211f }, 0, 1.5f, true },
    [OVERLAY_ICON_PAD] = { NULL, { { "", GLASS } }, { 1, 0, 0, -PI / 4 }, 0.35f, 1.5f, false, VIEW_CACHE_DIR "\\pad.ovi" },
    // AutoOffIcon, a power button on a ball (the dash's names for its parts are
    // a clock's), facing us and not turning. As the dash's: clear in front, so the
    // ball's inner disc and its groove show behind the sign.
    [OVERLAY_ICON_POWER] = { "settings3.xip",
                             { { "S_Main_clock_body01-FACES.xm", MILK },
                               { "S_Main_clock_face01-FACES.xm", { "", 0xC0F3FF6Bu, 0x0014C000u } },  // IconParts1
                               { "S_Main_clock_body02-FACES.xm", SIGN }, { "S_Main_clock_hourhand01-FACES.xm", SIGN } },
                             { 0, 1, 0, -0.2f }, 0.1f, 0, true },
};
#define ICON_KINDS (sizeof icon_specs / sizeof *icon_specs)
typedef struct Builtin {
    bool tried, ok;
    Mesh parts[ICON_PARTS];
    const u32 *colors[ICON_PARTS];
    u32 part_count, base[ICON_PARTS], vertex_count;
    float centre[3], scale;
    Mat turn;  // base
    u8 *vram;
    u32 address, half_bytes;
} Builtin;

static short quarter(float pixels);
static void color(const GPU *gpu, u32 argb);

// A triangle with a colour at each corner (shaded per vertex, as the dash).
typedef struct CTri { float p[3][2]; u32 c[3]; float t[3][2]; } CTri;  // t: texture coordinates

struct View {
    const GPU *gpu;
    const Screen *screen;
    Layout layout;
    u32 buffer[2];  // physical: the title's front buffer, ours
    u8 *ours;
    u32 shown;      // index into buffer
    GPU_TEXTURE background, sprite, frame_layer;
    // The menu, as the dash draws: at twice the size (4 samples a pixel) and
    // filtered down (view_menu_begin/end), shown as a layer over the frame.
    // 64 MB: drawn straight into menu_layer (ss 1; the big one is ~15 MB at 720p).
    GPU_TEXTURE menu_big, menu_layer;
    bool menu_ready, layer;  // layer: view_sink draws into menu_big (or menu_layer)
    float ss;                // the menu layer's scale: 2 supersampled, 1 straight
    // Opening and closing (view_fade): the title's picture as it was, sharp
    // and not dimmed, and how far the menu is in (0 the title, 1 the menu).
    GPU_TEXTURE snapshot;
    float fade;
    u32 failed;  // frames in a row the GPU did not draw
    // What each part of the menu covers in the layer (pixels: x0 y0 x1 y1;
    // empty when x0 > x1), so a part is cleared, drawn and filtered down
    // alone: filtering the whole layer costs ~28 ms at 720p.
    float part_box[VIEW_PARTS][4], dirty[4];
    int part;  // being drawn, or -1
    int frame_x, frame_y;  // where the frame layer goes
    u32 frame_w, frame_h;  // its size
    // The frame's triangles as gpu.dll takes them: runs of a premultiplied
    // colour, a count and that many Vertices2s words (twice the size, from
    // the layer's corner). Made from frame.tris or read from the cache.
    u32 *frame_runs, frame_run_words;
    u8 dash_key[16];  // settings3.xip's header: which dash the caches were made from
    bool noisy;            // the dash's "noisy camera": everything but the title's picture sways
    float sway_x, sway_y;  // this frame's sway, screen pixels
    u8 straight_in;        // the menu's paint drawn straight (no memory for its layer): its share, as the layers'
    Batch frame;
    Batch pod;           // the A pod's triangles (screen), for drawing elsewhere
    float pod_x, pod_y, pod_r;
    float buttons[2][3];  // left, right pod: x, y, radius
    bool have_buttons;
    struct {
        CTri *normal, *lit;
        u32 normal_count, lit_count;
        float x0, x1, y, h;                   // the face's box on screen
        float origin[3], across[3], down[3];  // the face in camera space: origin + s * across + t * down
        float focal;
    } slots[VIEW_SLOTS];  // the menu buttons, top to bottom
    GPU_TEXTURE slot_texture[2];  // outline, GameHilite_01 (none: shaded only)
    int onto;  // view_sink draws on this slot's face (-1: flat)
    float onto_shift[2];  // added to what is drawn first (view_onto_at: the box point under the anchor)
    u32 slot_count;
    u8 *vram;                      // the orb's vertices, read by the GPU: two halves, drawn and being filled
    u32 vram_address, half_bytes;  // the GPU's address; one half
    u32 fill;                      // the half prepare() writes (and the next frame draws)
    u32 orb_vertices;              // in one half
    OVERLAY_BOX box;               // where icons go: the orb's square
    bool orb_tried, orb_ok, orb_missing;  // loaded only when shown (orb_want); a mesh did not load
    bool orb_cached;               // its meshes are in the open cache
    const OVERLAY_ICON *icon;      // a plugin's icon instead of the orb, or NULL
    u32 icon_kind;                 // OVERLAY_ICON_*, as asked
    Builtin *builtin;              // the built-in icon drawn instead of the orb, or NULL
    Builtin builtins[ICON_KINDS];
    float speed;       // the turning pace, 1 = the icon's own
    float spin_time;   // seconds of turning at that pace, summed (a change of pace turns on from where it is)
    HANDLE orb_file;
    Xip orb_xip;
    bool orb_open;
    char *orb_text;
    Scene *orb_scene;
    Mesh meshes[MAX_MESHES];
    u32 mesh_count, orb_triangles;
    Mat view;          // the orb camera's
    float focal;
    Palette palettes[MAX_PALETTES];
    u32 palette_count;
    u32 cycles_walk, cycles_vertices, cycles_draw, tsc_start;  // timing, by the CPU's counter in 1024 cycles (no 64-bit division here)
    u32 computed;  // vertices computed (not reused) since the last log
    u32 tick_start;
    bool prepared;     // the next frame's orb is computed (while the GPU drew the last)
    float period;      // seconds from one shown frame to the next, last time
    u32 last_flip;
    Instance instances[MAX_INSTANCES];
    u32 instance_count;
    float seconds;  // for the spinners, this frame
    u32 frames, cpu_ms, frame_ms, last_log;  // timing, logged now and then
    u32 frame_start, sink_color;
    bool in_triangles;
};
static void track(View *v, float x, float y);

// --- the orb, live ----------------------------------------------------------------

static bool starts(const char *s, const char *prefix)
{
    while (*prefix && *s == *prefix) s++, prefix++;
    return !*prefix;
}

static bool wanted(const char *mesh)
{
    for (const char *const *p = orb_meshes; *p; p++)
        if (starts(mesh, *p)) return true;
    return false;
}

static bool keep(void *context, const char *mesh)
{
    (void)context;
    return wanted(mesh);
}

static bool same_name(const char *a, const char *b)
{
    while (*a && *a == *b) a++, b++;
    return *a == *b;
}

// Corners with the same position and normal (bit for bit) become one vertex:
// a hash table over the corners, then the vertices copied out at their count.
// normals may be NULL (all zero then).
static bool merge_corners(Mesh *m, const float *positions, const float *normals)
{
    u32 corners = m->triangles * 3, size = 1;
    while (size < corners * 2) size <<= 1;
    u32 *table = ExAllocatePool(size * 4);
    float *unique = ExAllocatePool(corners * 24);
    m->index = ExAllocatePool((corners + 1) * 2);  // even: DrawElements sends two a word
    bool ok = table && unique && m->index;
    u32 count = 0;
    for (u32 i = 0; ok && i < size; i++) table[i] = 0;
    for (u32 c = 0; ok && c < corners; c++) {
        float key[6] = { positions[c * 3], positions[c * 3 + 1], positions[c * 3 + 2], 0, 0, 0 };
        if (normals) key[3] = normals[c * 3], key[4] = normals[c * 3 + 1], key[5] = normals[c * 3 + 2];
        const u32 *k = (const u32 *)key;
        u32 h = (k[0] * 73856093u ^ k[1] * 19349663u ^ k[2] * 83492791u ^ k[3] * 2654435761u ^ k[4] * 40503u ^
                 k[5] * 97u) & (size - 1);
        for (;; h = (h + 1) & (size - 1)) {
            if (!table[h]) {
                if (count == 65535) {
                    ok = false;
                    break;
                }
                for (int i = 0; i < 6; i++) unique[count * 6 + i] = key[i];
                table[h] = ++count;
                m->index[c] = (u16)(count - 1);
                break;
            }
            const u32 *have = (const u32 *)&unique[(table[h] - 1) * 6];
            if (have[0] == k[0] && have[1] == k[1] && have[2] == k[2] && have[3] == k[3] && have[4] == k[4] &&
                have[5] == k[5]) {
                m->index[c] = (u16)(table[h] - 1);
                break;
            }
        }
    }
    if (ok) ok = (m->vertices = ExAllocatePool(count * 24)) != NULL;
    if (ok) {
        for (u32 i = 0; i < count * 6; i++) m->vertices[i] = unique[i];
        m->vertex_count = count;
        m->index[corners] = 0;
    }
    if (table) ExFreePool(table);
    if (unique) ExFreePool(unique);
    if (!ok && m->index) ExFreePool(m->index), m->index = NULL;
    return ok;
}

static const u32 *palette(View *v, const Material *material);

// First walk: load each wanted mesh once, and note each shape (instance)
// with its place among the vertices.
static void load_mesh(void *context, const Mat *transform, const char *material, const char *mesh)
{
    View *v = context;
    (void)transform;
    if (!wanted(mesh)) return;
    u32 i = 0;
    while (i < v->mesh_count && !same_name(v->meshes[i].name, mesh)) i++;
    if (i == v->mesh_count && v->mesh_count < MAX_MESHES) {
        Mesh *m = &v->meshes[v->mesh_count];
        u32 n = 0;
        for (; mesh[n] && n + 1 < sizeof m->name; n++) m->name[n] = mesh[n];
        m->name[n] = 0;
        float *normals;
        float *positions = xip_mesh(&v->orb_xip, mesh, &m->triangles, &normals);
        bool ok = positions && merge_corners(m, positions, normals);
        if (positions) render_free(positions);
        if (normals) render_free(normals);
        if (ok) v->mesh_count++;
        else note("gpu view: mesh %s not loaded", mesh), v->orb_missing = true;
    }
    if (v->instance_count == MAX_INSTANCES) return;
    Instance *in = &v->instances[v->instance_count++];  // also when not loaded: add_mesh() counts the same
    in->mesh = i, in->base = v->orb_vertices, in->valid = false;
    in->role = starts(mesh, "podsupport_") ? PART_ARM : PART_ORB;
    if (i >= v->mesh_count) return;
    in->colors = palette(v, material_find(material));
    v->orb_vertices += v->meshes[i].vertex_count;
    v->orb_triangles += v->meshes[i].triangles;
}

static bool same_transform(const Mat *a, const Mat *b)
{
    const u32 *x = (const u32 *)a, *y = (const u32 *)b;
    for (u32 i = 0; i < sizeof(Mat) / 4; i++)
        if (x[i] != y[i]) return false;
    return true;
}

// Memory, measured on hardware (2026-12-18): cached, but the Pentium III
// has no hardware prefetcher, so reading an array the cache does not hold
// waits ~150 cycles for every 32-byte line (~150 MB/s), and a write to such
// a line first reads it. Our arrays are bigger than the 128 KB L2, so every
// streaming loop asks for its lines ahead (SSE's prefetcht0).
#define AHEAD 256  // bytes: ~8 lines, enough to cover the wait
#define prefetch(p) __builtin_prefetch((const char *)(p), 0, 3)

// 1/sqrt(x) to about 0.03%: SSE's rsqrtss (this file is built with SSE).
typedef float v4sf __attribute__((vector_size(16)));
static float rsqrt(float x)
{
    v4sf v = { x, 0, 0, 0 };
    return __builtin_ia32_rsqrtss(v)[0];
}

static u32 to_int(float x)  // x >= 0, rounded (see quarter())
{
    union { float f; u32 u; } v = { x + 12582912.0f };
    return v.u - 0x4B400000u;
}

// A material's colours from side (edge-on) to front (facing us), linear in
// the facing as the dash's effect.vsh: side + (front - side) * |n.p|.
static const u32 *palette(View *v, const Material *material)
{
    for (u32 i = 0; i < v->palette_count; i++)
        if (v->palettes[i].material == material) return v->palettes[i].argb;
    Palette *p = &v->palettes[v->palette_count < MAX_PALETTES ? v->palette_count++ : MAX_PALETTES - 1];
    p->material = material;
    for (u32 i = 0; i < 256; i++) {
        u32 out = 0;
        for (int shift = 0; shift < 32; shift += 8) {
            float a = (float)(material->rim >> shift & 255), b = (float)(material->face >> shift & 255);
            out |= (to_int(a + (b - a) * (i / 255.0f)) & 255) << shift;
        }
        p->argb[i] = out;
    }
    return p->argb;
}

static u32 rdtsc(void);

// A shape's vertices for the GPU, as the dash's effect.vsh shades them: to
// view space, then the colour by |n.p| / |n||p| (normal and position there),
// and the screen in quarter pixels. Written in order to write-combined memory.
static void project(View *v, const Mat *transform, const Mesh *m, const u32 *colors, u32 *out)
{
    Mat mv = mat_mul(&v->view, transform);
    const Placement *pl = &v->layout.orb;
    // screen = x0 + sx * (640 + f * x), in quarter pixels (rounded as quarter())
    float ax = 4 * (pl->x0 + pl->sx * 640), bx = 4 * pl->sx * v->focal;
    float ay = 4 * (pl->y0 + pl->sy * 480), by = -4 * pl->sy * v->focal;
    const float m00 = mv.m[0][0], m01 = mv.m[0][1], m02 = mv.m[0][2], m03 = mv.m[0][3];
    const float m10 = mv.m[1][0], m11 = mv.m[1][1], m12 = mv.m[1][2], m13 = mv.m[1][3];
    const float m20 = mv.m[2][0], m21 = mv.m[2][1], m22 = mv.m[2][2], m23 = mv.m[2][3];
    const float *in = m->vertices;
    for (u32 i = 0; i < m->vertex_count; i++, in += 6, out += 2) {
        prefetch((const char *)in + AHEAD);
        float px = m00 * in[0] + m01 * in[1] + m02 * in[2] + m03;
        float py = m10 * in[0] + m11 * in[1] + m12 * in[2] + m13;
        float pz = m20 * in[0] + m21 * in[1] + m22 * in[2] + m23;
        float nx = m00 * in[3] + m01 * in[4] + m02 * in[5];
        float ny = m10 * in[3] + m11 * in[4] + m12 * in[5];
        float nz = m20 * in[3] + m21 * in[4] + m22 * in[5];
        float nnpp = (nx * nx + ny * ny + nz * nz) * (px * px + py * py + pz * pz);
        float d = nx * px + ny * py + nz * pz;
        float facing = nnpp > 0 ? (d < 0 ? -d : d) * rsqrt(nnpp) : 0;
        u32 level = to_int(facing * 255);
        float f = 1 / (pz < -0.05f ? -pz : 0.05f);  // the orb is in front: no clipping
        float sx = ax + bx * px * f, sy = ay + by * py * f;
        union { float f; u32 u; } x = { sx + 12582912.0f }, y = { sy + 12582912.0f };
        out[0] = ((x.u - 0x4B400000u) & 0xFFFF) | (y.u - 0x4B400000u) << 16;
        out[1] = colors[level > 255 ? 255 : level];
    }
}

// Per frame, each shape in scene order: its vertices into the half being
// filled, unless that half holds them for this transform already (shapes
// not under a turning spinner stay put).
static void add_mesh(void *context, const Mat *transform, const char *material, const char *mesh)
{
    View *v = context;
    (void)material;
    if (!wanted(mesh) || v->instance_count == MAX_INSTANCES) return;
    Instance *in = &v->instances[v->instance_count++];
    if (!in->valid || !same_transform(&in->transform, transform))
        in->transform = *transform, in->valid = true, in->written = 0;
    if (in->mesh >= v->mesh_count || in->written & 1 << v->fill) return;
    const Mesh *m = &v->meshes[in->mesh];
    project(v, transform, m, in->colors, (u32 *)(v->vram + v->fill * v->half_bytes) + in->base * 2);
    in->written |= 1 << v->fill;
    v->computed += m->vertex_count;
}

// The dash's script sets these rpm; ours turn slowly for the overlay:
// the four arms one way, the three shells at their own pace.
static float spin(void *context, const char *spinner)
{
    const View *v = context;
    float rpm = same_name(spinner, "MainPod_4_Spinner") ? 4
              : same_name(spinner, "MainPod_1_Spinner") ? -3
              : same_name(spinner, "MainPod_2_Spinner") ? 2
              : same_name(spinner, "MainPod_3_Spinner") ? -1.5f : 0;
    float turns = rpm * v->spin_time / 60;
    turns -= (int)turns;
    return turns * 2 * PI;
}

// --- built-in icons ----------------------------------------------------------------

static void icon_free(View *v, Builtin *b)
{
    for (u32 p = 0; p < b->part_count; p++)
        if (b->parts[p].vertices) ExFreePool(b->parts[p].vertices), ExFreePool(b->parts[p].index);
    if (b->vram) v->gpu->FreeMemory(b->vram);
    b->part_count = b->vertex_count = 0, b->vram = NULL, b->ok = false;
}

// The scene's transform of each of a placed icon's parts (the first shape of each mesh).
typedef struct IconPlace { const IconSpec *spec; Mat transform[ICON_PARTS]; bool found[ICON_PARTS]; } IconPlace;
static void icon_place(void *context, const Mat *transform, const char *material, const char *mesh)
{
    IconPlace *pl = context;
    (void)material;
    for (u32 p = 0; p < ICON_PARTS && pl->spec->parts[p].mesh; p++)
        if (!pl->found[p] && same_name(mesh, pl->spec->parts[p].mesh)) pl->transform[p] = *transform, pl->found[p] = true;
}

// The icon's meshes from its xip (merged; placed where the scene has them).
static bool icon_from_xip(View *v, const IconSpec *spec, Builtin *b)
{
    (void)v;
    bool ok;
    char path[128];
    u32 n = 0;
    for (const char *a = DASH_DATA; *a && n < sizeof path - 1; a++) path[n++] = *a;
    for (const char *a = spec->xip; *a && n < sizeof path - 1; a++) path[n++] = *a;
    path[n] = 0;
    HANDLE file = file_open(path);
    Xip xip;
    bool open = file && xip_open(&xip, file);
    ok = open;
    static IconPlace place;
    place.spec = spec;
    for (u32 p = 0; p < ICON_PARTS; p++) place.found[p] = false;
    if (ok && spec->placed) {
        char *text = xip_load(&xip, "default.xap", NULL);
        ok = text && scene_walk(text, icon_place, &place);
        if (text) render_free(text);
    }
    for (u32 p = 0; ok && p < ICON_PARTS && spec->parts[p].mesh; p++) {
        Mesh *m = &b->parts[p];
        float *normals;
        float *positions = xip_mesh(&xip, spec->parts[p].mesh, &m->triangles, &normals);
        if (spec->placed && !place.found[p]) ok = false;
        if (ok && positions && normals && spec->placed) {  // where the scene has it (normals: turned only)
            const Mat *t = &place.transform[p];
            for (u32 i = 0; i < m->triangles * 3; i++) {
                float *x = &positions[i * 3], *n = &normals[i * 3], q[3], r[3];
                for (int k = 0; k < 3; k++) {
                    q[k] = t->m[k][0] * x[0] + t->m[k][1] * x[1] + t->m[k][2] * x[2] + t->m[k][3];
                    r[k] = t->m[k][0] * n[0] + t->m[k][1] * n[1] + t->m[k][2] * n[2];
                }
                for (int k = 0; k < 3; k++) x[k] = q[k], n[k] = r[k];
            }
        }
        ok = ok && positions && merge_corners(m, positions, normals);
        if (positions) render_free(positions);
        if (normals) render_free(normals);
        if (!ok) break;
        b->part_count++;
    }
    if (open) xip_close(&xip);
    file_close(file);
    return ok;
}

static bool icon_cache_load(View *v, u32 kind, Builtin *b);
static void icon_cache_save(View *v, u32 kind, const Builtin *b);
static void icon_load(View *v, u32 kind, Builtin *b)
{
    const IconSpec *spec = &icon_specs[kind];
    u32 t0 = KeTickCount;
    b->tried = true;
    bool ok = icon_cache_load(v, kind, b);
    if (!ok && spec->xip && (ok = icon_from_xip(v, spec, b))) icon_cache_save(v, kind, b);
    for (u32 p = 0; ok && p < b->part_count; p++) {
        b->colors[p] = palette(v, &spec->parts[p].colors);
        b->base[p] = b->vertex_count;
        b->vertex_count += b->parts[p].vertex_count;
    }
    // Centre (of the bounds) and scale to a unit sphere.
    float lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f }, r2 = 0;
    for (u32 p = 0; ok && p < b->part_count; p++)
        for (u32 i = 0; i < b->parts[p].vertex_count; i++)
            for (int k = 0; k < 3; k++) {
                float x = b->parts[p].vertices[i * 6 + k];
                if (x < lo[k]) lo[k] = x;
                if (x > hi[k]) hi[k] = x;
            }
    for (int k = 0; k < 3; k++) b->centre[k] = (lo[k] + hi[k]) / 2;
    for (u32 p = 0; ok && p < b->part_count; p++)
        for (u32 i = 0; i < b->parts[p].vertex_count; i++) {
            const float *x = &b->parts[p].vertices[i * 6];
            float dx = x[0] - b->centre[0], dy = x[1] - b->centre[1], dz = x[2] - b->centre[2];
            float d = dx * dx + dy * dy + dz * dz;
            if (d > r2) r2 = d;
        }
    ok = ok && r2 > 0;
    if (ok) {
        b->scale = 1 / r_sqrt(r2);
        b->turn = mat_rotation(spec->base[0], spec->base[1], spec->base[2], spec->base[3]);
        b->half_bytes = (b->vertex_count * 8 + 63) & ~63u;
        unsigned long address = 0;
        b->vram = v->gpu->AllocMemory(2 * b->half_bytes, &address);
        b->address = address;
        ok = b->vram != NULL;
    }
    if (!ok) icon_free(v, b);
    b->ok = ok;
    note("gpu view: icon %u %s in %u ms: %u meshes, %u vertices", kind, ok ? "loaded" : "not loaded", KeTickCount - t0,
         b->part_count, b->vertex_count);
}

// The icon turned for v->seconds into the half being filled, shaded as the
// orb (|n.p| / |n||p| from our eye) and fitted to the orb's box.
#define ICON_EYE 3.5f          // the eye's distance, in the icon's radii
#define ICON_BOB_SECONDS 6.0f  // one bob up and down
#define ICON_SIZE 1.15f        // of the orb's box (the user's: fills the space better)
static void icon_vertices(View *v, Builtin *b)
{
    const IconSpec *spec = &icon_specs[v->icon_kind];
    float turns = spec->rpm * v->spin_time / 60;
    turns -= (int)turns;
    Mat spin = mat_rotation(0, 1, 0, turns * 2 * PI), tilt = mat_rotation(1, 0, 0, spec->tilt);
    Mat r = mat_mul(&spin, &b->turn);
    r = mat_mul(&tilt, &r);
    float s = b->scale;
    // to the unit sphere first: x' = r * (x - centre) * s
    const float m00 = r.m[0][0], m01 = r.m[0][1], m02 = r.m[0][2];
    const float m10 = r.m[1][0], m11 = r.m[1][1], m12 = r.m[1][2];
    const float m20 = r.m[2][0], m21 = r.m[2][1], m22 = r.m[2][2];
    const float cx = b->centre[0], cy = b->centre[1], cz = b->centre[2];
    // screen, quarter pixels: centre + k * x * EYE / (EYE - z); the sphere's
    // nearest point (z = 1) still inside the box
    float k = 4 * v->box.size / 2 * (ICON_EYE - 1) / ICON_EYE * 0.95f * ICON_SIZE;
    // and floating: a slow bob up and down, as the dash's objects do
    float bob = 0.02f * v->box.size * r_sin(2 * PI * v->seconds / ICON_BOB_SECONDS);
    float ox = 4 * (v->box.x + v->box.size / 2), oy = 4 * (v->box.y + v->box.size / 2 + bob);
    u32 *out = (u32 *)(b->vram + v->fill * b->half_bytes);
    for (u32 p = 0; p < b->part_count; p++) {
        const Mesh *m = &b->parts[p];
        const u32 *colors = b->colors[p];
        const float *in = m->vertices;
        for (u32 i = 0; i < m->vertex_count; i++, in += 6, out += 2) {
            prefetch((const char *)in + AHEAD);
            float x = (in[0] - cx) * s, y = (in[1] - cy) * s, z = (in[2] - cz) * s;
            float px = m00 * x + m01 * y + m02 * z, py = m10 * x + m11 * y + m12 * z;
            float pz = m20 * x + m21 * y + m22 * z - ICON_EYE;  // from the eye
            float nx = m00 * in[3] + m01 * in[4] + m02 * in[5];
            float ny = m10 * in[3] + m11 * in[4] + m12 * in[5];
            float nz = m20 * in[3] + m21 * in[4] + m22 * in[5];
            float nnpp = (nx * nx + ny * ny + nz * nz) * (px * px + py * py + pz * pz);
            float d = nx * px + ny * py + nz * pz;
            float facing = nnpp > 0 ? (d < 0 ? -d : d) * rsqrt(nnpp) : 0;
            u32 level = to_int(facing * 255);
            float f = ICON_EYE / -pz;
            union { float f; u32 u; } sx = { ox + k * px * f + 12582912.0f }, sy = { oy - k * py * f + 12582912.0f };
            out[0] = ((sx.u - 0x4B400000u) & 0xFFFF) | (sy.u - 0x4B400000u) << 16;
            out[1] = colors[level > 255 ? 255 : level];
        }
    }
    v->computed += b->vertex_count;
}

// --- the button pods ---------------------------------------------------------------

// A batch's extent on screen: centre and radius (half the larger side).
static bool extent(const Batch *b, float out[3])
{
    float lo_x = 1e9f, lo_y = 1e9f, hi_x = -1e9f, hi_y = -1e9f;
    for (u32 i = 0; i < b->count; i++)
        for (int k = 0; k < 3; k++) {
            const float *p = b->tris[i].p[k];
            if (p[0] < lo_x) lo_x = p[0];
            if (p[0] > hi_x) hi_x = p[0];
            if (p[1] < lo_y) lo_y = p[1];
            if (p[1] > hi_y) hi_y = p[1];
        }
    if (hi_x <= lo_x) return false;
    float w = hi_x - lo_x, h = hi_y - lo_y;
    out[0] = (lo_x + hi_x) / 2, out[1] = (lo_y + hi_y) / 2, out[2] = (w > h ? w : h) / 2;
    return true;
}

// A pod as the dash shows it, face-on: an egg in an egg, each its front half
// shaded by facing (dark where it looks at us, bright at the edge); the inner
// one's edge is the inner ring. Made once, at the origin with radius 1.
static const struct { const char *mesh; u32 rim, face; } pod_parts[] = {
    { "MU_select_pod_outer-FACES.xm", 0xFF9BE84Au, 0xF0062808u },
    { "MU_select_pod_inner-FACES.xm", 0xFFB4FF64u, 0x00000000u },
};
static u32 mix(u32 a, u32 b, float t)  // a to b
{
    u32 out = 0;
    for (int shift = 0; shift < 32; shift += 8) {
        float x = (float)(a >> shift & 255), y = (float)(b >> shift & 255);
        out |= (to_int(x + (y - x) * t) & 255) << shift;
    }
    return out;
}

// The pod's scene transform (its egg lies along a diagonal: the dash's
// camera sees it tilted), found by walking the scene.
typedef struct PodFind { Mat transform; bool found; } PodFind;
static void pod_find(void *context, const Mat *transform, const char *material, const char *mesh)
{
    PodFind *f = context;
    (void)material;
    if (!f->found && same_name(mesh, "MU_select_pod_outer-FACES.xm")) f->transform = *transform, f->found = true;
}

static bool make_pod(View *v, const Xip *xip)
{
    char *text = xip_load(xip, "default.xap", NULL);
    PodFind find = { { { { 0 } } }, false };
    if (text) scene_walk(text, pod_find, &find), render_free(text);
    if (!find.found) return false;
    // The frame camera's view, as view_open makes the orb's.
    const Camera *cam = &frame_camera;
    Mat rotation = mat_rotation(cam->axis[0], cam->axis[1], cam->axis[2], cam->angle), view;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) view.m[i][j] = rotation.m[j][i];
        view.m[i][3] = -(view.m[i][0] * cam->position[0] + view.m[i][1] * cam->position[1] + view.m[i][2] * cam->position[2]);
    }
    float half = cam->fov / 2, focal = 480 * r_cos(half) / r_sin(half);
    Mat mv = mat_mul(&view, &find.transform);
    const Placement *pl = &v->layout.frame;
    Batch *pod = &v->pod;
    pod->count = 0;
    for (u32 part = 0; part < sizeof pod_parts / sizeof *pod_parts; part++) {
        u32 triangles;
        float *normals;
        float *p = xip_mesh(xip, pod_parts[part].mesh, &triangles, &normals);
        if (!p || !normals) {
            if (p) render_free(p);
            if (normals) render_free(normals);
            return false;
        }
        if (!pod->tris) pod->tris = render_alloc(2 * triangles * sizeof(Tri)), pod->capacity = 2 * triangles;
        for (u32 t = 0; pod->tris && t < triangles && pod->count < pod->capacity; t++) {
            float sx[3], sy[3], facing = 0, d = 0;
            for (int k = 0; k < 3; k++) {
                const float *c = p + t * 9 + k * 3, *n = normals + t * 9 + k * 3;
                float px = mv.m[0][0] * c[0] + mv.m[0][1] * c[1] + mv.m[0][2] * c[2] + mv.m[0][3];
                float py = mv.m[1][0] * c[0] + mv.m[1][1] * c[1] + mv.m[1][2] * c[2] + mv.m[1][3];
                float pz = mv.m[2][0] * c[0] + mv.m[2][1] * c[1] + mv.m[2][2] * c[2] + mv.m[2][3];
                float nx = mv.m[0][0] * n[0] + mv.m[0][1] * n[1] + mv.m[0][2] * n[2];
                float ny = mv.m[1][0] * n[0] + mv.m[1][1] * n[1] + mv.m[1][2] * n[2];
                float nz = mv.m[2][0] * n[0] + mv.m[2][1] * n[1] + mv.m[2][2] * n[2];
                float nnpp = (nx * nx + ny * ny + nz * nz) * (px * px + py * py + pz * pz), dot = nx * px + ny * py + nz * pz;
                d += dot;
                facing += nnpp > 0 ? (dot < 0 ? -dot : dot) * rsqrt(nnpp) : 0;
                float f = focal / (pz < -0.05f ? -pz : 0.05f);
                sx[k] = pl->x0 + pl->sx * (640 + px * f), sy[k] = pl->y0 + pl->sy * (480 - py * f);
            }
            if (d >= 0) continue;  // the back half (its normals look away from us)
            Tri *out = &pod->tris[pod->count++];
            for (int k = 0; k < 3; k++) out->p[k][0] = sx[k], out->p[k][1] = sy[k];
            out->depth = 0;
            out->argb = mix(pod_parts[part].rim, pod_parts[part].face, facing / 3);
        }
        render_free(p), render_free(normals);
    }
    // Moved and sized for view_pod: centre and radius as the outer egg's (the first triangles).
    float e[3];
    if (!pod->count || !extent(pod, e)) return false;
    v->pod_x = e[0], v->pod_y = e[1], v->pod_r = e[2];
    return true;
}

// Where the frame's pods are (the dash's places; not drawn there). The frame
// is shown mirrored, so the dash's B (back) pod is on the right: letters go
// by place (B left, A right, as the dash has them on screen).
static void find_slots(View *v, const Xip *xip);
static void find_buttons(View *v, const Xip *xip)
{
    static const char *const select[] = { "MU_select_pod_outer", NULL }, *const back[] = { "MU_back_pod_outer", NULL };
    Batch a = { 0 }, b = { 0 };
    float a_pod[3], b_pod[3];
    bool ok = scene_batch(xip, select, &frame_camera, &v->layout.frame, &a) && extent(&a, a_pod);
    ok = ok && scene_batch(xip, back, &frame_camera, &v->layout.frame, &b) && extent(&b, b_pod);
    if (a.tris) render_free(a.tris);
    if (b.tris) render_free(b.tris);
    ok = ok && make_pod(v, xip);
    if (!ok) return;
    bool a_left = a_pod[0] < b_pod[0];
    for (int k = 0; k < 3; k++) v->buttons[0][k] = a_left ? a_pod[k] : b_pod[k], v->buttons[1][k] = a_left ? b_pod[k] : a_pod[k];
    v->have_buttons = true;
    note("gpu view: pods at %u,%u and %u,%u, radius %u; %u triangles", (u32)v->buttons[0][0], (u32)v->buttons[0][1],
         (u32)v->buttons[1][0], (u32)v->buttons[1][1], (u32)v->buttons[0][2], v->pod.count);
}

// --- the menu buttons ------------------------------------------------------------

// The settings menu's buttons, where the dash has them in the panel. Each is
// a thin slab whose face is planar-mapped with a texture, and the dash's
// script picks it: outline.tga for every button (dark, the lime line along
// the bottom and the notched ends), GameHilite_01.bmp for the focused one.
// Projected once through the frame camera, shaded per vertex by facing.
static const char *const slot_meshes[] = { "S_Home_menubutton_01-FACES.xm", "S_Home_menubutton_02-FACES.xm",
                                           "S_Home_menubutton_03-FACES.xm", "S_Home_menubutton_04-FACES.xm",
                                           "S_Home_menubutton_06-FACES.xm", "S_Home_menubutton_07-FACES.xm" };
#define SLOT_MESHES (sizeof slot_meshes / sizeof *slot_meshes)
typedef struct SlotFind { Mat transform[SLOT_MESHES]; bool found[SLOT_MESHES]; } SlotFind;
static void slot_find(void *context, const Mat *transform, const char *material, const char *mesh)
{
    SlotFind *f = context;
    (void)material;
    for (u32 i = 0; i < SLOT_MESHES; i++)
        if (!f->found[i] && same_name(mesh, slot_meshes[i])) f->transform[i] = *transform, f->found[i] = true;
}

// The frame camera's view matrix and focal length (as scene_batch uses).
static Mat slot_camera(const Mat *transform, float *focal)
{
    const Camera *cam = &frame_camera;
    Mat rotation = mat_rotation(cam->axis[0], cam->axis[1], cam->axis[2], cam->angle), view;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) view.m[i][j] = rotation.m[j][i];
        view.m[i][3] = -(view.m[i][0] * cam->position[0] + view.m[i][1] * cam->position[1] + view.m[i][2] * cam->position[2]);
    }
    float half = cam->fov / 2;
    *focal = 480 * r_cos(half) / r_sin(half);
    return mat_mul(&view, transform);
}

// A camera-space point on screen (pixels).
static void slot_screen(const View *v, float focal, const float *c, float *out)
{
    const Placement *pl = &v->layout.frame;
    float f = focal / (c[2] < -0.05f ? -c[2] : 0.05f);
    out[0] = pl->x0 + pl->sx * (640 + c[0] * f), out[1] = pl->y0 + pl->sy * (480 - c[1] * f);
}

static void transformed(const Mat *m, const float *p, float *out)
{
    for (int i = 0; i < 3; i++) out[i] = m->m[i][0] * p[0] + m->m[i][1] * p[1] + m->m[i][2] * p[2] + m->m[i][3];
}

// A mesh through the frame camera: screen corners, their texture coordinates
// (uv may be NULL), and a colour at each from its normal (rim to face by
// facing, as batch_add's falloff).
static CTri *project_shaded(View *v, const Mat *transform, const float *p, const float *n, const float *uv,
                            u32 triangles, const Material *m, u32 *count)
{
    float focal;
    Mat mv = slot_camera(transform, &focal);
    CTri *out = render_alloc(triangles * sizeof(CTri));
    *count = 0;
    for (u32 t = 0; out && t < triangles; t++) {
        CTri *o = &out[*count];
        bool behind = false;
        for (int k = 0; k < 3; k++) {
            const float *c = p + t * 9 + k * 3, *nn = n + t * 9 + k * 3;
            float q[3];
            transformed(&mv, c, q);
            float nx = mv.m[0][0] * nn[0] + mv.m[0][1] * nn[1] + mv.m[0][2] * nn[2];
            float ny = mv.m[1][0] * nn[0] + mv.m[1][1] * nn[1] + mv.m[1][2] * nn[2];
            float nz = mv.m[2][0] * nn[0] + mv.m[2][1] * nn[1] + mv.m[2][2] * nn[2];
            if (q[2] > -0.05f) behind = true;
            float nnpp = (nx * nx + ny * ny + nz * nz) * (q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
            float d = nx * q[0] + ny * q[1] + nz * q[2];
            float facing = nnpp > 0 ? (d < 0 ? -d : d) * rsqrt(nnpp) : 0;
            if (facing > 1) facing = 1;
            slot_screen(v, focal, q, o->p[k]);
            o->c[k] = mix(m->rim, m->face, facing * r_sqrt(facing));
            o->t[k][0] = uv ? uv[(t * 3 + k) * 2] : 0, o->t[k][1] = uv ? uv[(t * 3 + k) * 2 + 1] : 0;
        }
        if (!behind) (*count)++;
    }
    return out;
}

// A dash texture (XPR0: 0x800 header, then DXT1 blocks) from an xip.
static bool slot_texture(View *v, const Xip *xip, const char *name, GPU_TEXTURE *texture)
{
    u32 bytes = 0;
    u8 *xbx = xip ? (u8 *)xip_load(xip, name, &bytes) : NULL;
    bool ok = xbx && bytes >= 0x800 + 512 * 64 / 2 && xbx[0x19] == 0x0C && (xbx[0x1A] >> 4) == 9 && (xbx[0x1B] & 15) == 6 &&
              v->gpu->TexImage2D(texture, GPU_DXT1, 512, 64, xbx + 0x800);
    if (xbx) render_free(xbx);
    return ok;
}

static void find_slots(View *v, const Xip *xip)
{
    char *text = xip_load(xip, "default.xap", NULL);
    if (!text) return;
    static SlotFind find;
    for (u32 i = 0; i < SLOT_MESHES; i++) find.found[i] = false;
    scene_walk(text, slot_find, &find);
    render_free(text);

    // the two looks; GameHilite_01 is only in default.xip
    HANDLE file = file_open(DASH_DATA "default.xip");
    Xip dash;
    bool dash_open = file && xip_open(&dash, file);
    bool textured = slot_texture(v, xip, "outline.xbx", &v->slot_texture[0]) &&
                    slot_texture(v, dash_open ? &dash : NULL, "GameHilite_01.xbx", &v->slot_texture[1]);
    if (dash_open) xip_close(&dash);
    file_close(file);
    if (!textured) {
        for (int i = 0; i < 2; i++)
            if (v->slot_texture[i].pixels) v->gpu->DeleteTexture(&v->slot_texture[i]);
    }
    static const Material white = { "", 0xFF8C8C8Cu, 0xFFFFFFFFu };  // the texture, darker edge-on
    const Material *flat = textured ? &white : material_find("FlatSurfaces"), *lit = textured ? &white : material_find("GameHilite");

    for (u32 i = 0; i < SLOT_MESHES && v->slot_count < VIEW_SLOTS; i++) {
        u32 triangles;
        float *normals = NULL, *uvs = NULL;
        float *positions = find.found[i] ? xip_mesh_uv(xip, slot_meshes[i], &triangles, &normals, &uvs) : NULL;
        bool ok = positions && normals && (uvs || !textured);
        typeof(v->slots[0]) *s = &v->slots[v->slot_count];
        // its face: the slab is thin along local y, the face planar-mapped in x and z
        float lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f };
        for (u32 j = 0; ok && j < triangles * 3; j++)
            for (int k = 0; k < 3; k++) {
                if (positions[j * 3 + k] < lo[k]) lo[k] = positions[j * 3 + k];
                if (positions[j * 3 + k] > hi[k]) hi[k] = positions[j * 3 + k];
            }
        // Mirrored end to end (x), as the dash shows it.
        for (u32 j = 0; ok && j < triangles * 3; j++)
            positions[j * 3] = lo[0] + hi[0] - positions[j * 3], normals[j * 3] = -normals[j * 3];
        if (ok) {
            s->normal = project_shaded(v, &find.transform[i], positions, normals, uvs, triangles, flat, &s->normal_count);
            s->lit = project_shaded(v, &find.transform[i], positions, normals, uvs, triangles, lit, &s->lit_count);
            ok = s->normal && s->lit && s->normal_count;
            if (!ok && s->normal) render_free(s->normal);
            if (!ok && s->lit) render_free(s->lit);
        }
        if (positions) render_free(positions);
        if (normals) render_free(normals);
        if (uvs) render_free(uvs);
        if (!ok) continue;
        if (hi[1] - lo[1] > 0.5f * (hi[2] - lo[2])) {  // not the slab expected: no text on its plane
            render_free(s->normal), render_free(s->lit);
            continue;
        }

        // the face's corners in camera space, by (u, v) across it
        float focal, corner[2][2][3], screen[2][2][2];
        Mat mv = slot_camera(&find.transform[i], &focal);
        for (int a = 0; a < 2; a++)
            for (int b = 0; b < 2; b++) {
                float local[3] = { a ? hi[0] : lo[0], (lo[1] + hi[1]) / 2, b ? hi[2] : lo[2] };
                transformed(&mv, local, corner[a][b]);
                slot_screen(v, focal, corner[a][b], screen[a][b]);
            }
        // which way u and v run on screen: s goes left to right, t top to bottom
        float ux = screen[1][0][0] + screen[1][1][0] - screen[0][0][0] - screen[0][1][0];
        float vx = screen[0][1][0] + screen[1][1][0] - screen[0][0][0] - screen[1][0][0];
        bool swap = (vx < 0 ? -vx : vx) > (ux < 0 ? -ux : ux);
        float box[2][2][3], at[2][2][2];  // [s][t]
        for (int si = 0; si < 2; si++)
            for (int ti = 0; ti < 2; ti++) {
                int a = swap ? ti : si, b = swap ? si : ti;
                for (int k = 0; k < 3; k++) box[si][ti][k] = corner[a][b][k];
                at[si][ti][0] = screen[a][b][0], at[si][ti][1] = screen[a][b][1];
            }
        if (at[1][0][0] + at[1][1][0] < at[0][0][0] + at[0][1][0])  // s backwards: swap its ends
            for (int ti = 0; ti < 2; ti++)
                for (int k = 0; k < 3; k++) {
                    float t3 = box[0][ti][k]; box[0][ti][k] = box[1][ti][k], box[1][ti][k] = t3;
                    if (k < 2) { float t2 = at[0][ti][k]; at[0][ti][k] = at[1][ti][k], at[1][ti][k] = t2; }
                }
        if (at[0][1][1] + at[1][1][1] < at[0][0][1] + at[1][0][1])  // t backwards
            for (int si = 0; si < 2; si++)
                for (int k = 0; k < 3; k++) {
                    float t3 = box[si][0][k]; box[si][0][k] = box[si][1][k], box[si][1][k] = t3;
                    if (k < 2) { float t2 = at[si][0][k]; at[si][0][k] = at[si][1][k], at[si][1][k] = t2; }
                }
        for (int k = 0; k < 3; k++)
            s->origin[k] = box[0][0][k], s->across[k] = box[1][0][k] - box[0][0][k], s->down[k] = box[0][1][k] - box[0][0][k];
        s->focal = focal;
        // the box the menu lays text in: the face's mean edges
        float top = (at[0][0][1] + at[1][0][1]) / 2, bottom = (at[0][1][1] + at[1][1][1]) / 2;
        s->x0 = (at[0][0][0] + at[0][1][0]) / 2, s->x1 = (at[1][0][0] + at[1][1][0]) / 2;
        s->y = (top + bottom) / 2, s->h = bottom - top;
        v->slot_count++;
    }
    for (u32 i = 1; i < v->slot_count; i++)  // top to bottom
        for (u32 j = i; j > 0 && v->slots[j].y < v->slots[j - 1].y; j--) {
            typeof(v->slots[0]) t = v->slots[j];
            v->slots[j] = v->slots[j - 1], v->slots[j - 1] = t;
        }
    if (v->slot_count)
        note("gpu view: %u menu buttons%s, %u..%u wide, first at y %u, height %u", v->slot_count,
             textured ? " (textured)" : "", (u32)v->slots[0].x0, (u32)v->slots[0].x1, (u32)v->slots[0].y, (u32)v->slots[0].h);
}

u32 view_slots(View *v, float slots[VIEW_SLOTS][4])
{
    for (u32 i = 0; i < v->slot_count; i++)
        slots[i][0] = v->slots[i].x0, slots[i][1] = v->slots[i].x1, slots[i][2] = v->slots[i].y, slots[i][3] = v->slots[i].h;
    return v->slot_count;
}

static u32 premultiplied(u32 argb)
{
    u32 al = argb >> 24;
    return al << 24 | ((argb >> 16 & 255) * al / 255) << 16 | ((argb >> 8 & 255) * al / 255) << 8 | (argb & 255) * al / 255;
}

// A colour of what is drawn straight into the frame: faded as the layers.
static u32 faded(const View *v, u32 argb)
{
    return (argb >> 24) * v->straight_in / 255 << 24 | (argb & 0xFFFFFF);
}

void view_slot(View *v, u32 slot, bool lit)
{
    if (slot >= v->slot_count) return;
    const GPU *gpu = v->gpu;
    const CTri *t = lit ? v->slots[slot].lit : v->slots[slot].normal;
    u32 n = lit ? v->slots[slot].lit_count : v->slots[slot].normal_count;
    const GPU_TEXTURE *texture = &v->slot_texture[lit ? 1 : 0];
    bool textured = texture->pixels != NULL;
    if (textured) {
        if (v->in_triangles) gpu->End(), v->in_triangles = false;
        gpu->BindTexture(texture);
        gpu->Enable(GPU_TEXTURE_2D);
        gpu->Begin(GPU_TRIANGLES);
    } else if (!v->in_triangles) {
        gpu->Begin(GPU_TRIANGLES), v->in_triangles = true;
    }
    for (u32 i = 0; i < n; i++)
        for (int k = 0; k < 3; k++) {
            color(gpu, v->layer ? premultiplied(t[i].c[k]) : faded(v, t[i].c[k]));
            if (textured) gpu->TexCoord2f(t[i].t[k][0], t[i].t[k][1]);
            float x = v->layer ? (t[i].p[k][0] - v->frame_x) * v->ss : t[i].p[k][0];
            float y = v->layer ? (t[i].p[k][1] - v->frame_y) * v->ss : t[i].p[k][1];
            if (v->layer) track(v, x, y);
            gpu->Vertex2s(quarter(x), quarter(y));
        }
    if (textured) gpu->End(), gpu->Disable(GPU_TEXTURE_2D);
    v->sink_color = 0x00ABCDEFu;  // the sink sets its colour again
}

void view_onto(View *v, int slot)
{
    v->onto = slot >= 0 && (u32)slot < v->slot_count ? slot : -1;
    v->onto_shift[0] = v->onto_shift[1] = 0;
}

// On the slot's plane, laid out around the plane's point under (x, y): the
// screen ray there meets the plane (origin + s * across + t * down = l * ray).
void view_onto_at(View *v, int slot, float x, float y)
{
    view_onto(v, slot);
    if (v->onto < 0) return;
    const typeof(v->slots[0]) *s = &v->slots[v->onto];
    const Placement *pl = &v->layout.frame;
    float ray[3] = { ((x - pl->x0) / pl->sx - 640) / s->focal, (480 - (y - pl->y0) / pl->sy) / s->focal, -1 };
    // columns: across, down, -ray; right side: -origin
    const float *a = s->across, *b = s->down, c[3] = { -ray[0], -ray[1], -ray[2] }, r[3] = { -s->origin[0], -s->origin[1], -s->origin[2] };
#define DET3(p, q, w) (p[0] * (q[1] * w[2] - q[2] * w[1]) - q[0] * (p[1] * w[2] - p[2] * w[1]) + w[0] * (p[1] * q[2] - p[2] * q[1]))
    float det = DET3(a, b, c);
    if (det > -1e-9f && det < 1e-9f) return;
    float u = DET3(r, b, c) / det, t = DET3(a, r, c) / det;
#undef DET3
    float bx = s->x0 + u * (s->x1 - s->x0), by = s->y - s->h / 2 + t * s->h;
    v->onto_shift[0] = bx - x, v->onto_shift[1] = by - y;
}

// A point of the slot's box (screen pixels, as view_slots gives it) on the
// button's face: through its plane and the camera, so text lies on it in
// perspective as the dash's 3D text does.
static void onto_face(const View *v, float *p)
{
    const typeof(v->slots[0]) *s = &v->slots[v->onto];
    float px = p[0] + v->onto_shift[0], py = p[1] + v->onto_shift[1];
    float u = (px - s->x0) / (s->x1 - s->x0), t = (py - (s->y - s->h / 2)) / s->h, c[3];
    for (int k = 0; k < 3; k++) c[k] = s->origin[k] + u * s->across[k] + t * s->down[k];
    slot_screen(v, s->focal, c, p);
}

bool view_buttons(View *v, float pods[2][3])
{
    if (!v->have_buttons) return false;
    for (int i = 0; i < 2; i++)
        for (int k = 0; k < 3; k++) pods[i][k] = v->buttons[i][k];
    return true;
}

void view_pod(View *v, float x, float y, float r, bool mirror)
{
    if (!v->have_buttons || v->pod_r <= 0) return;
    float s = r / v->pod_r, sx = mirror ? -s : s;
    for (u32 i = 0; i < v->pod.count; i++) {
        const Tri *t = &v->pod.tris[i];
        float p[3][2];
        for (int k = 0; k < 3; k++) p[k][0] = x + (t->p[k][0] - v->pod_x) * sx, p[k][1] = y + (t->p[k][1] - v->pod_y) * s;
        view_sink(v, p[0], p[1], p[2], t->argb);
    }
}

// --- open and close ----------------------------------------------------------------

// The picture on screen into a texture (RGB565, its size: the background is
// half the screen's), dimmed as screen_dim does or not. By the GPU: on the
// hardware it lies in a tiled region (at 720p on .27), which the display and
// the GPU see through the tiling but the CPU sees scrambled. Sampled midway
// between texels, the linear filter averages each 2x2 block.
static bool background_by_gpu(View *v, const GPU_TEXTURE *into, bool dim)
{
    const Screen *s = v->screen;
    const GPU *gpu = v->gpu;
    u32 w = into->width, h = into->height;
    // A texture starts at 128 bytes, a screen may not (Unreal Championship's loading
    // screen, at ..40: the GPU refused it): from the 128 before, those pixels skipped.
    u32 address = (u32)s->bits & 0x0FFFFFFF, skip = (address & 127) / (s->bpp == 32 ? 4 : 2);
    GPU_TEXTURE screen = { NULL, address & ~127u, s->width + skip, s->height, s->pitch,
                           s->bpp == 32 ? GPU_RGBA8 : GPU_RGB565 };
    float left = (float)skip / screen.width;
    GPU_SURFACE target = { into->address, into->pitch, w, h, 16, 0 };
    if (!gpu->BeginFrame(&target)) return false;
    gpu->Disable(GPU_BLEND);
    gpu->BindTexture(&screen);
    gpu->Enable(GPU_TEXTURE_2D);
    gpu->Begin(GPU_QUADS);
    gpu->Color4ub(255, 255, 255, 255);
    gpu->TexCoord2f(left, 0), gpu->Vertex3f(0, 0, 0);
    gpu->TexCoord2f(1, 0), gpu->Vertex3f(w, 0, 0);
    gpu->TexCoord2f(1, 1), gpu->Vertex3f(w, h, 0);
    gpu->TexCoord2f(left, 1), gpu->Vertex3f(0, h, 0);
    gpu->End();
    gpu->Disable(GPU_TEXTURE_2D);
    if (dim) {  // screen_dim's 0xA8041004 over it
        gpu->Enable(GPU_BLEND);
        gpu->BlendFunc(GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
        gpu->Begin(GPU_QUADS);
        gpu->Color4ub(0x04, 0x10, 0x04, 0xA8);
        gpu->Vertex3f(0, 0, 0), gpu->Vertex3f(w, 0, 0), gpu->Vertex3f(w, h, 0), gpu->Vertex3f(0, h, 0);
        gpu->End();
    }
    gpu->BindTexture(NULL);
    if (gpu->EndFrame()) return true;
    v->failed++;
    return false;
}

static bool make_background(View *v)
{
    const Screen *s = v->screen;
    u32 w = s->width / 2, h = s->height / 2;
    if (!v->gpu->TexImage2D(&v->background, GPU_RGB565, w, h, NULL)) return false;
    if ((s->bpp == 32 || s->bpp == 16) && background_by_gpu(v, &v->background, true)) {
        // The sharp picture for opening and closing: ~1.8 MB at 720p, if there.
        // Not when what must follow would not fit then.
        u32 rest = (s->pitch * s->height + s->width * s->height * 6) / 1024 + 2 * VIEW_SPARE_KB;
        if (free_kb() >= rest && v->gpu->TexImage2D(&v->snapshot, GPU_RGB565, s->width, s->height, NULL) &&
            !background_by_gpu(v, &v->snapshot, false))
            v->gpu->DeleteTexture(&v->snapshot), v->snapshot.pixels = NULL;
        return true;
    }
    // 15-bit screens: by the CPU (right where the screen is not tiled).
    for (u32 y = 0; y < h; y++) {
        volatile u16 *to = (volatile u16 *)((u8 *)v->background.pixels + y * v->background.pitch);
        for (u32 x = 0; x < w; x++) {
            u32 r = 0, g = 0, b = 0;
            for (u32 k = 0; k < 4; k++) {
                const u8 *p = s->bits + (y * 2 + k / 2) * s->pitch + (x * 2 + k % 2) * (s->bpp == 32 ? 4 : 2);
                if (s->bpp == 32) {
                    u32 c = *(const u32 *)p;
                    r += c >> 16 & 255, g += c >> 8 & 255, b += c & 255;
                } else {
                    u32 c = *(const u16 *)p;
                    if (s->bpp == 16) r += (c >> 11) << 3, g += (c >> 5 & 63) << 2, b += (c & 31) << 3;
                    else r += (c >> 10 & 31) << 3, g += (c >> 5 & 31) << 3, b += (c & 31) << 3;
                }
            }
            r = (r / 4 * 0x57 + 0x04 * 0xA8) / 255, g = (g / 4 * 0x57 + 0x10 * 0xA8) / 255, b = (b / 4 * 0x57 + 0x04 * 0xA8) / 255;  // dimmed
            to[x] = (u16)((r >> 3) << 11 | (g >> 2) << 5 | b >> 3);
        }
    }
    return true;
}

// --- the open cache ------------------------------------------------------------
//
// What view_open makes from the dash's scenes is the same every time for a
// screen size: the frame's triangles, the pods, the menu buttons (with their
// textures) and the orb's meshes. Made on the first open, then read in order
// (~1.7 MB at 720p) instead of parsing settings3's scene five times and
// reading its meshes in small pieces (~320 ms at 720p, 2026-12-20).
// Not the frame layer's pixels: 3.5 MB at 720p reads slower than it draws.
#define VIEW_CACHE_MAGIC 0x31435656u  // "VVC1"
#define VIEW_CACHE_VERSION 2           // raise when what view_open makes from the dash's files changes
#define SLOT_TEXTURE_BYTES (512 * 64 / 2)

typedef struct CacheHead {
    u32 magic, version, width, height;
    u8 xips[3][16];  // the dash files' headers: another dash, another cache
    u32 frame_words, pod_count, have_buttons, slot_count, textured, mesh_count;
    int frame_x, frame_y;
    u32 frame_w, frame_h, frame_triangles;
    float buttons[2][3], pod[3];
    struct { u32 normal_count, lit_count; float x0, x1, y, h, origin[3], across[3], down[3], focal; } slots[VIEW_SLOTS];
    struct { char name[48]; u32 triangles, vertex_count; } meshes[MAX_MESHES];
} CacheHead;
#define CACHE_KEY_BYTES (16 + 3 * 16)  // magic to xips

static void copy(void *to, const void *from, u32 bytes)
{
    __asm__ volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(bytes) : : "memory");
}

static void cache_key(View *v, CacheHead *h, char *path)
{
    static const char *const xips[3] = { DASH_DATA "settings3.xip", DASH_DATA "default.xip", DASH_DATA "mainmenu5.xip" };
    u8 *b = (u8 *)h;
    for (u32 i = 0; i < sizeof *h; i++) b[i] = 0;
    h->magic = VIEW_CACHE_MAGIC, h->version = VIEW_CACHE_VERSION, h->width = v->screen->width, h->height = v->screen->height;
    for (int i = 0; i < 3; i++) {
        HANDLE f = file_open(xips[i]);
        if (f) file_read(f, 0, h->xips[i], 16);
        file_close(f);
    }
    copy(v->dash_key, h->xips[0], 16);
    const char *dir = VIEW_CACHE_DIR "\\view-";
    u32 n = 0;
    while (*dir) path[n++] = *dir++;
    u32 size[2] = { h->width, h->height };
    for (int k = 0; k < 2; k++) {
        char digits[8];
        int d = 0;
        do digits[d++] = (char)('0' + size[k] % 10); while ((size[k] /= 10) && d < 8);
        while (d) path[n++] = digits[--d];
        if (!k) path[n++] = 'x';
    }
    const char *ext = ".ovv";
    while (*ext) path[n++] = *ext++;
    path[n] = 0;
}

static u32 cache_body(const CacheHead *h)
{
    u32 n = h->frame_words * 4 + h->pod_count * sizeof(Tri);
    for (u32 i = 0; i < h->slot_count; i++) n += (h->slots[i].normal_count + h->slots[i].lit_count) * sizeof(CTri);
    if (h->textured) n += 2 * SLOT_TEXTURE_BYTES;
    for (u32 i = 0; i < h->mesh_count; i++) n += h->meshes[i].vertex_count * 24 + h->meshes[i].triangles * 6;
    return n;
}

static void meshes_free(View *v)
{
    for (u32 i = 0; i < v->mesh_count; i++) {
        if (v->meshes[i].vertices) ExFreePool(v->meshes[i].vertices);
        if (v->meshes[i].index) ExFreePool(v->meshes[i].index);
        v->meshes[i].vertices = NULL, v->meshes[i].index = NULL;
    }
    v->mesh_count = 0;
}

// Back to nothing loaded (a cache that did not read through).
static void cache_drop(View *v)
{
    if (v->frame.tris) render_free(v->frame.tris);
    if (v->pod.tris) render_free(v->pod.tris);
    if (v->frame_runs) render_free(v->frame_runs);
    v->frame = (Batch){ 0 }, v->pod = (Batch){ 0 }, v->frame_runs = NULL, v->frame_run_words = 0;
    for (u32 i = 0; i < v->slot_count; i++) {
        if (v->slots[i].normal) render_free(v->slots[i].normal);
        if (v->slots[i].lit) render_free(v->slots[i].lit);
        v->slots[i].normal = v->slots[i].lit = NULL;
    }
    v->slot_count = 0, v->have_buttons = false;
    for (int i = 0; i < 2; i++)
        if (v->slot_texture[i].pixels) v->gpu->DeleteTexture(&v->slot_texture[i]), v->slot_texture[i] = (GPU_TEXTURE){ 0 };
}

// The cache's body, read through a window (not all of it next to what is made from it).
#define READ_WINDOW 65536
typedef struct Reader { HANDLE file; u8 *window; u32 at, left, from, have; } Reader;
static bool take(Reader *r, void *to, u32 bytes)
{
    u8 *out = to;
    if (!out) return false;
    while (bytes) {
        if (r->from == r->have) {
            u32 n = READ_WINDOW - r->at % READ_WINDOW;  // aligned in the file from the second on
            if (n > r->left) n = r->left;
            if (!n || !file_read(r->file, r->at, r->window, n)) return false;
            r->at += n, r->left -= n, r->from = 0, r->have = n;
        }
        u32 n = r->have - r->from < bytes ? r->have - r->from : bytes;
        copy(out, r->window + r->from, n);
        out += n, r->from += n, bytes -= n;
    }
    return true;
}

static CacheHead cache_head;  // of the cache in use

static u32 cache_orb(const CacheHead *h)  // the orb's meshes, at the end
{
    u32 n = 0;
    for (u32 i = 0; i < h->mesh_count; i++) n += h->meshes[i].vertex_count * 24 + h->meshes[i].triangles * 6;
    return n;
}

static bool cache_load(View *v)
{
    static CacheHead want;
    char path[96];
    cache_key(v, &want, path);
    u32 t0 = KeTickCount;
    HANDLE f = file_open(path);
    bool ok = f && file_read(f, 0, &cache_head, sizeof cache_head);
    for (u32 i = 0; ok && i < CACHE_KEY_BYTES; i++) ok = ((u8 *)&cache_head)[i] == ((u8 *)&want)[i];
    ok = ok && cache_head.mesh_count <= MAX_MESHES && cache_head.slot_count <= VIEW_SLOTS && cache_head.frame_words && cache_head.frame_words < 4000000 &&
         cache_head.frame_w && cache_head.frame_w <= 4096 && cache_head.frame_h && cache_head.frame_h <= 4096 &&
         cache_head.pod_count < 100000;
    for (u32 i = 0; ok && i < cache_head.slot_count; i++) ok = cache_head.slots[i].normal_count < 100000 && cache_head.slots[i].lit_count < 100000;
    for (u32 i = 0; ok && i < cache_head.mesh_count; i++) ok = cache_head.meshes[i].vertex_count < 65536 && cache_head.meshes[i].triangles < 200000;
    u32 size = ok ? cache_body(&cache_head) - cache_orb(&cache_head) : 0;
    Reader r = { f, ok ? render_alloc(READ_WINDOW) : NULL, sizeof cache_head, size, 0, 0 };
    ok = ok && r.window;
#define TAKE(to, bytes) (ok = ok && take(&r, (to), (bytes)))
    if (ok) {
        v->frame_runs = render_alloc(cache_head.frame_words * 4), v->frame_run_words = cache_head.frame_words;
        TAKE(v->frame_runs, cache_head.frame_words * 4);
        v->frame_x = cache_head.frame_x, v->frame_y = cache_head.frame_y, v->frame_w = cache_head.frame_w, v->frame_h = cache_head.frame_h;
        v->frame.count = cache_head.frame_triangles;  // for the log
        v->pod.tris = render_alloc((cache_head.pod_count ? cache_head.pod_count : 1) * sizeof(Tri)), v->pod.count = v->pod.capacity = cache_head.pod_count;
        TAKE(v->pod.tris, cache_head.pod_count * sizeof(Tri));
        v->pod_x = cache_head.pod[0], v->pod_y = cache_head.pod[1], v->pod_r = cache_head.pod[2];
        for (int i = 0; i < 2; i++)
            for (int k = 0; k < 3; k++) v->buttons[i][k] = cache_head.buttons[i][k];
        v->have_buttons = cache_head.have_buttons;
        for (u32 i = 0; ok && i < cache_head.slot_count; i++) {
            typeof(v->slots[0]) *s = &v->slots[i];
            typeof(cache_head.slots[0]) *c = &cache_head.slots[i];
            s->normal_count = c->normal_count, s->lit_count = c->lit_count;
            s->x0 = c->x0, s->x1 = c->x1, s->y = c->y, s->h = c->h, s->focal = c->focal;
            for (int k = 0; k < 3; k++) s->origin[k] = c->origin[k], s->across[k] = c->across[k], s->down[k] = c->down[k];
            s->normal = render_alloc((c->normal_count ? c->normal_count : 1) * sizeof(CTri));
            s->lit = render_alloc((c->lit_count ? c->lit_count : 1) * sizeof(CTri));
            v->slot_count = i + 1;
            TAKE(s->normal, c->normal_count * sizeof(CTri));
            TAKE(s->lit, c->lit_count * sizeof(CTri));
        }
        for (int i = 0; ok && cache_head.textured && i < 2; i++)
            ok = v->gpu->TexImage2D(&v->slot_texture[i], GPU_DXT1, 512, 64, NULL) &&
                 take(&r, v->slot_texture[i].pixels, SLOT_TEXTURE_BYTES);
    }
    if (r.window) render_free(r.window);
    file_close(f);
    if (!ok) cache_drop(v);
    if (ok) note("gpu view: from the cache in %u ms (%u KB): %u buttons%s", KeTickCount - t0, size / 1024,
                 v->slot_count, cache_head.textured ? " (textured)" : "");
    else if (f) note("gpu view: cache %s not usable, made again", path);
    v->orb_cached = ok && cache_head.mesh_count;
    return ok;
}

// The orb's meshes, from the cache cache_load() read the rest of.
static bool cache_load_orb(View *v)
{
    static CacheHead key;
    char path[96];
    cache_key(v, &key, path);
    HANDLE f = file_open(path);
    u32 size = cache_orb(&cache_head);
    Reader r = { f, f ? render_alloc(READ_WINDOW) : NULL, sizeof cache_head + cache_body(&cache_head) - size, size, 0, 0 };
    bool ok = r.window != NULL;
    for (u32 i = 0; ok && i < cache_head.mesh_count; i++) {
        Mesh *m = &v->meshes[i];
        copy(m->name, cache_head.meshes[i].name, sizeof m->name);
        m->triangles = cache_head.meshes[i].triangles, m->vertex_count = cache_head.meshes[i].vertex_count;
        m->vertices = ExAllocatePool(m->vertex_count * 24);
        m->index = ExAllocatePool((m->triangles * 3 + 1) * 2);
        v->mesh_count = i + 1;
        TAKE(m->vertices, m->vertex_count * 24);
        TAKE(m->index, m->triangles * 6);
        if (ok) m->index[m->triangles * 3] = 0;
    }
#undef TAKE
    if (r.window) render_free(r.window);
    file_close(f);
    if (!ok) meshes_free(v);
    return ok;
}

static void cache_save(View *v)
{
    static CacheHead h;
    char path[96];
    cache_key(v, &h, path);
    u32 t0 = KeTickCount;
    h.frame_words = v->frame_run_words, h.pod_count = v->pod.count, h.have_buttons = v->have_buttons;
    h.frame_x = v->frame_x, h.frame_y = v->frame_y, h.frame_w = v->frame_w, h.frame_h = v->frame_h;
    h.frame_triangles = v->frame.count;
    for (int i = 0; i < 2; i++)
        for (int k = 0; k < 3; k++) h.buttons[i][k] = v->buttons[i][k];
    h.pod[0] = v->pod_x, h.pod[1] = v->pod_y, h.pod[2] = v->pod_r;
    h.slot_count = v->slot_count;
    for (u32 i = 0; i < v->slot_count; i++) {
        typeof(v->slots[0]) *s = &v->slots[i];
        typeof(h.slots[0]) *c = &h.slots[i];
        c->normal_count = s->normal_count, c->lit_count = s->lit_count;
        c->x0 = s->x0, c->x1 = s->x1, c->y = s->y, c->h = s->h, c->focal = s->focal;
        for (int k = 0; k < 3; k++) c->origin[k] = s->origin[k], c->across[k] = s->across[k], c->down[k] = s->down[k];
    }
    h.textured = v->slot_texture[0].pixels && v->slot_texture[1].pixels;
    h.mesh_count = v->mesh_count;
    for (u32 i = 0; i < v->mesh_count; i++) {
        copy(h.meshes[i].name, v->meshes[i].name, sizeof h.meshes[i].name);
        h.meshes[i].triangles = v->meshes[i].triangles, h.meshes[i].vertex_count = v->meshes[i].vertex_count;
    }
    if (!v->frame_run_words) return;
    dir_make(VIEW_CACHE_DIR);
    HANDLE f = file_create(path);
    u32 at = sizeof h;
#define PUT(from, bytes) (ok = ok && file_write(f, at, (from), (bytes)), at += (bytes))
    h.magic = 0;  // written last: a cache cut short is never read
    bool ok = f && file_write(f, 0, &h, sizeof h);
    PUT(v->frame_runs, v->frame_run_words * 4);
    if (v->pod.count) PUT(v->pod.tris, v->pod.count * sizeof(Tri));
    for (u32 i = 0; i < v->slot_count; i++) {
        if (v->slots[i].normal_count) PUT(v->slots[i].normal, v->slots[i].normal_count * sizeof(CTri));
        if (v->slots[i].lit_count) PUT(v->slots[i].lit, v->slots[i].lit_count * sizeof(CTri));
    }
    for (int i = 0; h.textured && i < 2; i++) PUT(v->slot_texture[i].pixels, SLOT_TEXTURE_BYTES);
    for (u32 i = 0; i < v->mesh_count; i++) {
        PUT(v->meshes[i].vertices, v->meshes[i].vertex_count * 24);
        PUT(v->meshes[i].index, v->meshes[i].triangles * 6);
    }
#undef PUT
    h.magic = VIEW_CACHE_MAGIC;
    ok = ok && file_write(f, 0, &h, sizeof h);
    if (f && !ok) file_discard(f);
    file_close(f);
    note("gpu view: cache %s %s in %u ms (%u KB)", path, ok ? "written" : "NOT written", KeTickCount - t0, at / 1024);
}


// A built-in icon's merged meshes (any screen size): icon-N.ovi, ~15 ms
// saved each time one is first shown in an open.
typedef struct IconHead {
    u32 magic, version, kind;
    u8 dash[16];
    u32 part_count;
    struct { u32 triangles, vertex_count; } parts[ICON_PARTS];
} IconHead;
#define ICON_CACHE_MAGIC 0x31494956u  // "VII1"

static void icon_path(char *path, u32 kind)
{
    const char *dir = VIEW_CACHE_DIR "\\icon-";
    u32 n = 0;
    while (*dir) path[n++] = *dir++;
    if (kind >= 10) path[n++] = (char)('0' + kind / 10 % 10);
    path[n++] = (char)('0' + kind % 10);
    for (const char *e = ".ovi"; *e;) path[n++] = *e++;
    path[n] = 0;
}

static bool icon_cache_load(View *v, u32 kind, Builtin *b)
{
    static IconHead h;
    char path[96];
    const char *ours = icon_specs[kind].file;  // same format; no dash file behind it
    if (!ours) icon_path(path, kind);
    HANDLE f = file_open(ours ? ours : path);
    bool ok = f && file_read(f, 0, &h, sizeof h) && h.magic == ICON_CACHE_MAGIC &&
              (ours || (h.version == VIEW_CACHE_VERSION && h.kind == kind)) && h.part_count && h.part_count <= ICON_PARTS;
    for (u32 i = 0; ok && !ours && i < 16; i++) ok = h.dash[i] == v->dash_key[i];
    u32 at = sizeof h;
    for (u32 p = 0; ok && p < h.part_count; p++) {
        Mesh *m = &b->parts[p];
        m->triangles = h.parts[p].triangles, m->vertex_count = h.parts[p].vertex_count;
        ok = m->vertex_count && m->vertex_count < 65536 && m->triangles && m->triangles < 200000;
        m->vertices = ok ? ExAllocatePool(m->vertex_count * 24) : NULL;
        m->index = ok ? ExAllocatePool((m->triangles * 3 + 1) * 2) : NULL;
        b->part_count = p + 1;  // icon_free() takes it back if not ok
        ok = m->vertices && m->index && file_read(f, at, m->vertices, m->vertex_count * 24);
        at += m->vertex_count * 24;
        ok = ok && file_read(f, at, m->index, m->triangles * 6);
        at += m->triangles * 6;
        if (ok) m->index[m->triangles * 3] = 0;
    }
    file_close(f);
    if (!ok) {
        for (u32 p = 0; p < b->part_count; p++) {
            if (b->parts[p].vertices) ExFreePool(b->parts[p].vertices);
            if (b->parts[p].index) ExFreePool(b->parts[p].index);
            b->parts[p].vertices = NULL, b->parts[p].index = NULL;
        }
        b->part_count = 0;
    }
    return ok;
}

static void icon_cache_save(View *v, u32 kind, const Builtin *b)
{
    static IconHead h;
    char path[96];
    icon_path(path, kind);
    u8 *raw = (u8 *)&h;
    for (u32 i = 0; i < sizeof h; i++) raw[i] = 0;
    h.version = VIEW_CACHE_VERSION, h.kind = kind, h.part_count = b->part_count;
    copy(h.dash, v->dash_key, 16);
    for (u32 p = 0; p < b->part_count; p++)
        h.parts[p].triangles = b->parts[p].triangles, h.parts[p].vertex_count = b->parts[p].vertex_count;
    dir_make(VIEW_CACHE_DIR);
    HANDLE f = file_create(path);
    bool ok = f && file_write(f, 0, &h, sizeof h);  // magic 0 until all is there
    u32 at = sizeof h;
    for (u32 p = 0; ok && p < b->part_count; p++) {
        ok = file_write(f, at, b->parts[p].vertices, b->parts[p].vertex_count * 24);
        at += b->parts[p].vertex_count * 24;
        ok = ok && file_write(f, at, b->parts[p].index, b->parts[p].triangles * 6);
        at += b->parts[p].triangles * 6;
    }
    h.magic = ICON_CACHE_MAGIC;
    ok = ok && file_write(f, 0, &h, sizeof h);
    if (f && !ok) file_discard(f);
    file_close(f);
}

static bool make_frame_layer(View *v);

static void orb_view(View *v)
{
    // The orb camera's view (inverse of T(position) * R(axis, angle)) and
    // focal length, as batch_add() makes them.
    const Camera *cam = &orb_camera;
    Mat rotation = mat_rotation(cam->axis[0], cam->axis[1], cam->axis[2], cam->angle);
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) v->view.m[i][j] = rotation.m[j][i];
        v->view.m[i][3] = -(v->view.m[i][0] * cam->position[0] + v->view.m[i][1] * cam->position[1] +
                            v->view.m[i][2] * cam->position[2]);
    }
    float half = cam->fov / 2;
    v->focal = 480 * r_cos(half) / r_sin(half);
    // The square its parts cover, as measured on screen (2026-12-25), so that
    // an icon can go there without loading the orb (~2 MB).
    float s = v->screen->height / 960.0f;
    v->box = (OVERLAY_BOX){ (v->screen->width - 1280 * s) / 2 + 780.7f * s, 207.7f * s, 413.3f * s };
    v->icon_kind = ~0u;  // none asked yet
}

static bool orb_open_scene(View *v)
{
    v->orb_file = file_open(DASH_DATA "mainmenu5.xip");
    v->orb_open = v->orb_file && xip_open(&v->orb_xip, v->orb_file);
    v->orb_text = v->orb_open ? xip_load(&v->orb_xip, "default.xap", NULL) : NULL;
    v->orb_scene = v->orb_text ? scene_open(v->orb_text) : NULL;
    if (v->orb_scene) scene_prune(v->orb_scene, keep, NULL);  // a frame walks only the orb's branches
    return v->orb_scene != NULL;
}

// Its meshes and the sprite.
static bool orb_load(View *v)
{
    scene_draw(v->orb_scene, load_mesh, NULL, v);
    v->half_bytes = (v->orb_vertices * 8 + 63) & ~63u;
    unsigned long address = 0;
    v->vram = v->half_bytes ? v->gpu->AllocMemory(2 * v->half_bytes, &address) : NULL;
    v->vram_address = address;
    bool ok = v->vram != NULL && !v->orb_missing;
    if (ok) {
        u32 bytes;
        u8 *xbx = (u8 *)xip_load(&v->orb_xip, "xbox4.xbx", &bytes);  // XPR0: 0x800 header, 256x256 swizzled ARGB
        if (xbx && bytes >= 0x800 + 256 * 256 * 4) v->gpu->TexImage2D(&v->sprite, GPU_RGBA8_SWIZZLED, 256, 256, xbx + 0x800);
        if (xbx) render_free(xbx);
        ok = v->sprite.pixels != NULL;
    }
    return ok;
}

static void orb_free(View *v)
{
    if (v->vram) v->gpu->FreeMemory(v->vram);
    if (v->sprite.pixels) v->gpu->DeleteTexture(&v->sprite);
    meshes_free(v);
    if (v->orb_scene) scene_close(v->orb_scene);
    if (v->orb_text) render_free(v->orb_text);
    if (v->orb_open) xip_close(&v->orb_xip);
    file_close(v->orb_file);
    v->vram = NULL, v->sprite.pixels = NULL, v->orb_scene = NULL, v->orb_text = NULL, v->orb_open = false, v->orb_file = NULL;
    v->instance_count = v->orb_vertices = v->orb_triangles = 0;
    v->orb_ok = v->orb_missing = false;
}

// All of the orb, or (short of memory) nothing of it. Once in an open.
static bool orb_want(View *v)
{
    if (v->orb_tried) return v->orb_ok;
    u32 t0 = KeTickCount;
    v->orb_tried = true;
    if (v->orb_cached) cache_load_orb(v);  // else from the dash's file
    v->orb_ok = orb_open_scene(v) && orb_load(v);
    note("gpu view: orb %s in %u ms: %u triangles in %u meshes, %u shapes, %u vertices (%u KB for the GPU)",
         v->orb_ok ? "loaded" : "not loaded", KeTickCount - t0, v->orb_triangles, v->mesh_count, v->instance_count, v->orb_vertices,
         2 * v->half_bytes / 1024);
    if (!v->orb_ok) orb_free(v);
    return v->orb_ok;
}

static bool short_of_memory;
bool view_short(void) { return short_of_memory; }

View *view_open(const GPU *gpu, const Screen *screen)
{
    View *v = ExAllocatePool(sizeof(View));
    if (!v) return NULL;
    *v = (View){ 0 };
    v->gpu = gpu, v->screen = screen, v->speed = 1, v->onto = -1, v->part = -1, v->fade = 1;
    // Supersampled only past 64 MB: the big layers are ~15 MB each at 720p
    // (from above 64 MB where the loader and the title allow it: gpu.c).
    MM_STATISTICS memory = { sizeof(memory) };
    v->ss = NT_SUCCESS(MmQueryStatistics(&memory)) && memory.TotalPhysicalPages > 64 * 256 ? 2 : 1;
    v->layout = cache_layout(screen->width, screen->height);
    screen_vsync_reset();
    orb_view(v);
    u32 t0 = KeTickCount, step[8], n = 0;  // where the time goes (logged)
    bool ok = make_background(v);
    step[n++] = KeTickCount;
    if (v->failed) {  // refused: nothing more until the title has run (menu_run's caller)
        note("gpu view: the first frame failed");
        view_close(v);
        return NULL;
    }

    u32 size = screen->pitch * screen->height;
    unsigned long ours = 0;
    bool no_room = ok && !(v->ours = gpu->AllocMemory(size, &ours));
    if (no_room) note("no %u KB in one piece for the menu's screen", size / 1024);
    ok = v->ours != NULL;
    if (ok) v->buffer[0] = screen_start(), v->buffer[1] = ours;

    step[n++] = KeTickCount;
    bool cached = ok && cache_load(v);
    HANDLE settings = ok && !cached ? file_open(DASH_DATA "settings3.xip") : NULL;
    Xip frame_xip;
    if (cached) {
        step[n++] = KeTickCount;
    } else if (settings && xip_open(&frame_xip, settings)) {
        ok = scene_batch(&frame_xip, frame_meshes, &frame_camera, &v->layout.frame, &v->frame);
        step[n++] = KeTickCount;
        if (ok) find_buttons(v, &frame_xip), find_slots(v, &frame_xip);
        xip_close(&frame_xip);
    } else {
        ok = false;
    }
    file_close(settings);
    while (n < 3) step[n++] = KeTickCount;
    step[n++] = KeTickCount;
    ok = ok && make_frame_layer(v);
    step[n++] = KeTickCount;

    if (ok && !cached && orb_want(v)) {  // the cache holds it too
        cache_save(v);
        if (free_kb() < 4 * VIEW_SPARE_KB) orb_free(v), v->orb_tried = false;
    }
    if (v->frame.tris) render_free(v->frame.tris), v->frame.tris = NULL;  // in the layer now
    if (v->frame_runs) render_free(v->frame_runs), v->frame_runs = NULL;
    step[n++] = KeTickCount;
    note("gpu view open, ms: background %u, our buffer %u, frame scene (or cache) %u, buttons %u, frame layer %u, cache written %u",
         step[0] - t0, step[1] - step[0], step[2] - step[1], step[3] - step[2], step[4] - step[3], step[5] - step[4]);
    note("gpu view %s in %u ms: frame %u triangles, %u KB free", ok ? "ready" : "failed", KeTickCount - t0, v->frame.count, free_kb());
    short_of_memory = !ok && !v->failed && (no_room || free_kb() < VIEW_SPARE_KB);
    if (!ok || v->failed) {
        view_close(v);
        return NULL;
    }
    return v;
}

/* xemu keeps what was drawn on the PC's GPU and writes it to a target's memory
 * later: after a quick reboot, over the new kernel's (error 21 or an abort,
 * going from NFS Underground 2 to the dashboard). A CPU write ends that. */
static void end_drawing(void *pixels)
{
    for (u32 at = 0, size = pixels ? MmQueryAllocationSize(pixels) : 0; at < size; at += PAGE_SIZE) *(volatile u32 *)((u8 *)pixels + at) = 0;
}

void view_close(View *v)
{
    if (!v) return;
    if (v->buffer[0]) screen_show(v->buffer[0]);  // the title's picture again
    if (v->ours) {
        LARGE_INTEGER interval = { .QuadPart = -40 * 10000 };  // past the next scan-out before freeing ours
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
        end_drawing(v->ours);
        MmFreeContiguousMemory(v->ours);
    }
    GPU_TEXTURE *drawn[] = { &v->background, &v->snapshot, &v->frame_layer, &v->menu_layer, &v->menu_big, &v->slot_texture[0], &v->slot_texture[1] };
    for (u32 i = 0; i < sizeof drawn / sizeof *drawn; i++) end_drawing(drawn[i]->pixels);
    if (v->background.pixels) v->gpu->DeleteTexture(&v->background);
    if (v->snapshot.pixels) v->gpu->DeleteTexture(&v->snapshot);
    if (v->frame_layer.pixels) v->gpu->DeleteTexture(&v->frame_layer);
    if (v->menu_layer.pixels) v->gpu->DeleteTexture(&v->menu_layer);
    if (v->menu_big.pixels) v->gpu->DeleteTexture(&v->menu_big);
    for (int i = 0; i < 2; i++)
        if (v->slot_texture[i].pixels) v->gpu->DeleteTexture(&v->slot_texture[i]);
    if (v->frame.tris) render_free(v->frame.tris);
    if (v->frame_runs) render_free(v->frame_runs);
    if (v->pod.tris) render_free(v->pod.tris);
    for (u32 i = 0; i < v->slot_count; i++) render_free(v->slots[i].normal), render_free(v->slots[i].lit);
    orb_free(v);
    for (u32 i = 0; i < ICON_KINDS; i++) icon_free(v, &v->builtins[i]);
    v->gpu->Release();
    ExFreePool(v);
}

// --- a frame ----------------------------------------------------------------------------

// Screen pixels to gpu.dll's Vertex2s quarter pixels, rounded.
static short quarter(float pixels)
{
    // Adding 1.5 * 2^23 leaves the rounded integer in the low mantissa bits:
    // no x87 conversion (each reloads the control word; slow, more so in xemu).
    union { float f; u32 u; } v = { pixels * 4 + 12582912.0f };
    return (short)(v.u - 0x4B400000u);
}

static void color(const GPU *gpu, u32 argb)
{
    gpu->Color4ub(argb >> 16 & 255, argb >> 8 & 255, argb & 255, argb >> 24);
}

// A batch's triangles, moved by (-x0, -y0); premultiplied colours for a layer.
/* The dash's look: its device draws with 4-sample supersampling and a
 * Gaussian filter (D3DMULTISAMPLE_4_SAMPLES_SUPERSAMPLE_GAUSSIAN, xboxdash.xbe
 * 0x2cd50). Ours: draw at twice the size, then this filter down: four
 * bilinear taps 0.75 texel off the centre, a quarter each, added (ONE, ONE)
 * into the cleared small texture: [1 3 3 1]/8 each way. Premultiplied. */
// big filtered down into small, in small's rectangle x0 y0 x1 y1 (pixels;
// NULL: all of it); the rest of small is kept.
static bool downsample_rect(View *v, const GPU_TEXTURE *big, const GPU_TEXTURE *small, const int *rect)
{
    const GPU *gpu = v->gpu;
    GPU_SURFACE target = { small->address, small->pitch, small->width, small->height, 32, 1 };
    if (!gpu->BeginFrame(&target)) return false;
    int all[4] = { 0, 0, (int)small->width, (int)small->height };
    const int *r = rect ? rect : all;
    gpu->Scissor(r[0], r[1], r[2] - r[0], r[3] - r[1]);
    gpu->ClearColor(0, 0, 0, 0);
    gpu->Clear(GPU_COLOR_BUFFER_BIT);
    gpu->Enable(GPU_BLEND);
    gpu->BlendFunc(GPU_ONE, GPU_ONE);
    gpu->BindTexture(big);
    gpu->Enable(GPU_TEXTURE_2D);
    float w = small->width, h = small->height, ox = 0.75f / big->width, oy = 0.75f / big->height;
    float x0 = r[0], y0 = r[1], x1 = r[2], y1 = r[3], u0 = x0 / w, v0 = y0 / h, u1 = x1 / w, v1 = y1 / h;
    gpu->Begin(GPU_QUADS);
    gpu->Color4ub(64, 64, 64, 64);
    for (int tap = 0; tap < 4; tap++) {
        float sx = tap & 1 ? ox : -ox, sy = tap & 2 ? oy : -oy;
        gpu->TexCoord2f(u0 + sx, v0 + sy), gpu->Vertex3f(x0, y0, 0);
        gpu->TexCoord2f(u1 + sx, v0 + sy), gpu->Vertex3f(x1, y0, 0);
        gpu->TexCoord2f(u1 + sx, v1 + sy), gpu->Vertex3f(x1, y1, 0);
        gpu->TexCoord2f(u0 + sx, v1 + sy), gpu->Vertex3f(x0, y1, 0);
    }
    gpu->End();
    gpu->Disable(GPU_TEXTURE_2D);
    gpu->BindTexture(NULL);
    return gpu->EndFrame();
}

static bool downsample(View *v, const GPU_TEXTURE *big, const GPU_TEXTURE *small)
{
    return downsample_rect(v, big, small, NULL);
}

static void box_empty(float *b) { b[0] = b[1] = 1e9f, b[2] = b[3] = -1e9f; }
static void box_add(float *b, float x, float y)
{
    if (x < b[0]) b[0] = x;
    if (y < b[1]) b[1] = y;
    if (x > b[2]) b[2] = x;
    if (y > b[3]) b[3] = y;
}
static void box_union(float *b, const float *o)
{
    if (o[0] > o[2]) return;
    box_add(b, o[0], o[1]), box_add(b, o[2], o[3]);
}
// A point drawn into the big layer (its pixels), for the part being drawn.
static void track(View *v, float x, float y)
{
    if (v->part >= 0) box_add(v->part_box[v->part], x / v->ss, y / v->ss);
}

/* The frame never moves: drawn once into an RGBA8 texture the size of its
 * bounds (premultiplied: blend ONE, 1-SRC_ALPHA keeps the alpha right),
 * then laid on each frame as one quad. */
// frame.tris to frame_runs (and the layer's place and size).
static bool make_frame_runs(View *v)
{
    const Screen *s = v->screen;
    float x0 = s->width, y0 = s->height, x1 = 0, y1 = 0;
    for (u32 i = 0; i < v->frame.count; i++)
        for (int k = 0; k < 3; k++) {
            const float *p = v->frame.tris[i].p[k];
            if (p[0] < x0) x0 = p[0];
            if (p[0] > x1) x1 = p[0];
            if (p[1] < y0) y0 = p[1];
            if (p[1] > y1) y1 = p[1];
        }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > s->width) x1 = s->width;
    if (y1 > s->height) y1 = s->height;
    if (x1 <= x0 || y1 <= y0) return false;
    v->frame_x = (int)x0, v->frame_y = (int)y0;
    v->frame_w = (u32)x1 + 1 - v->frame_x, v->frame_h = (u32)y1 + 1 - v->frame_y;
    u32 *out = render_alloc(v->frame.count * 5 * 4 + 8);
    if (!out) return false;
    u32 n = 0, run = 0, last = 0;
    for (u32 i = 0; i < v->frame.count; i++) {
        const Tri *t = &v->frame.tris[i];
        if (i == 0 || t->argb != last) {
            u32 c = t->argb, a = c >> 24;
            last = c;
            out[n] = a << 24 | ((c >> 16 & 255) * a / 255) << 16 | ((c >> 8 & 255) * a / 255) << 8 | (c & 255) * a / 255;
            run = n + 1, out[run] = 0, n += 2;
        }
        for (int k = 0; k < 3; k++)
            out[n++] = (u32)(u16)quarter((t->p[k][0] - v->frame_x) * 2) | (u32)(u16)quarter((t->p[k][1] - v->frame_y) * 2) << 16;
        out[run] += 3;
    }
    v->frame_runs = out, v->frame_run_words = n;
    return true;
}

// The runs drawn: at twice the size, or halved.
static void frame_draw(View *v, bool twice)
{
    const GPU *gpu = v->gpu;
    static u32 half[192];
    gpu->Begin(GPU_TRIANGLES);
    for (u32 i = 0; i + 2 <= v->frame_run_words;) {
        u32 count = v->frame_runs[i + 1];
        const u32 *xy = &v->frame_runs[i + 2];
        if (i + 2 + count > v->frame_run_words) break;
        color(gpu, v->frame_runs[i]);
        if (twice) {
            gpu->Vertices2s((const unsigned long *)xy, count);
        } else {
            for (u32 j = 0; j < count;) {
                u32 m = count - j < 192 ? count - j : 192;
                for (u32 k = 0; k < m; k++) {
                    u32 w = xy[j + k];
                    half[k] = (u32)(u16)((short)(u16)w / 2) | (u32)(u16)((short)(w >> 16) / 2) << 16;
                }
                gpu->Vertices2s((const unsigned long *)half, m), j += m;
            }
        }
        i += 2 + count;
    }
    gpu->End();
}

static bool make_frame_layer(View *v)
{
    if (!v->frame_runs && !make_frame_runs(v)) return false;
    u32 w = v->frame_w, h = v->frame_h;
    u32 t0 = KeTickCount;
    if (!v->gpu->TexImage2D(&v->frame_layer, GPU_RGBA8, w, h, NULL)) return false;
    // The menu's layer: the same place; its big texture stays while open.
    // The frame is drawn at twice the size into that big one first and
    // filtered down (the dash's look): it is not the menu's yet, and one
    // 14 MB texture (720p) less is made. Without it, straight.
    // With little memory the icon goes first, and the text is drawn every frame.
    if (free_kb() >= w * h * 4 / 1024 + VIEW_SPARE_KB && v->gpu->TexImage2D(&v->menu_layer, GPU_RGBA8, w, h, NULL) && v->ss > 1 &&
        !v->gpu->TexImage2D(&v->menu_big, GPU_RGBA8, 2 * w, 2 * h, NULL))
        v->ss = 1;  // the menu straight into its layer
    if (!v->menu_layer.pixels) v->ss = 1;
    u32 t1 = KeTickCount;
    bool super = v->ss > 1;
    const GPU_TEXTURE *into = super ? &v->menu_big : &v->frame_layer;
    GPU_SURFACE layer = { into->address, into->pitch, into->width, into->height, 32, 1 };
    const GPU *gpu = v->gpu;
    bool ok = gpu->BeginFrame(&layer);
    if (ok) {
        gpu->ClearColor(0, 0, 0, 0);
        gpu->Clear(GPU_COLOR_BUFFER_BIT);
        gpu->Enable(GPU_BLEND);
        gpu->BlendFunc(GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA);
        frame_draw(v, super);
        ok = gpu->EndFrame();
    }
    u32 t2 = KeTickCount;
    if (ok && super) ok = downsample(v, &v->menu_big, &v->frame_layer);
    note("gpu view: frame layer %ux%u%s, menu %s; ms: textures %u, draw %u, filter %u", w, h, super ? " (supersampled)" : "",
         !v->menu_layer.pixels ? "drawn every frame" : v->ss > 1 ? "supersampled" : "layered, not supersampled", t1 - t0,
         t2 - t1, KeTickCount - t2);
    return ok;
}

// The xbox4 sprite on a disc with a soft rim, mirrored (as band_sprite).
static void sprite(View *v)
{
    const GPU *gpu = v->gpu;
    const Layout *l = &v->layout;
    if (!v->sprite.pixels) return;
    float cx = l->sprite_x, cy = l->sprite_y, r = l->sprite_r, inner = r * 0.94f;
    gpu->BindTexture(&v->sprite);
    gpu->Enable(GPU_TEXTURE_2D);
    gpu->Begin(GPU_TRIANGLES);
    const int SEGMENTS = 48;
    for (int i = 0; i < SEGMENTS; i++) {
        float a0 = 2 * PI * i / SEGMENTS, a1 = 2 * PI * (i + 1) / SEGMENTS;
        float c0 = r_cos(a0), s0 = r_sin(a0), c1 = r_cos(a1), s1 = r_sin(a1);
        // centre, inner ring (opaque) and outer ring (clear): 3 triangles
        float ring[4][3] = { { c0 * inner, s0 * inner, 255 }, { c1 * inner, s1 * inner, 255 }, { c1 * r, s1 * r, 0 },
                             { c0 * r, s0 * r, 0 } };
        const float centre[3] = { 0, 0, 255 };
        const float *order[9] = { centre, ring[0], ring[1], ring[0], ring[2], ring[1], ring[0], ring[3], ring[2] };
        for (int k = 0; k < 9; k++) {
            float dx = order[k][0], dy = order[k][1];
            float fx = -dx / (2 * r) + 0.5f, fy = dy / (2 * r) + 0.5f;  // mirrored
            gpu->Color4ub(255, 255, 255, (u8)order[k][2]);
            gpu->TexCoord2f(l->sprite_u0 + fx * (l->sprite_u1 - l->sprite_u0), l->sprite_u0 + fy * (l->sprite_u1 - l->sprite_u0));
            gpu->Vertex3f(cx + dx, cy + dy, 0);
        }
    }
    gpu->End();
    gpu->Disable(GPU_TEXTURE_2D);
}

static u32 rdtsc(void)  // the CPU's cycle counter / 1024
{
    u32 lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return hi << 22 | lo >> 10;
}

// The orb for a time: walked, its moved shapes' vertices computed into the
// other half (the CPU's part of a frame; the GPU may be drawing this half).
static void prepare(View *v, float seconds)
{
    u32 start = KeTickCount;
    if (seconds > v->seconds) v->spin_time += (seconds - v->seconds) * v->speed;
    v->seconds = seconds;
    v->fill ^= 1;
    v->instance_count = 0;
    // The dash's noisy camera (xboxdash.xbe, its Viewpoint): T = seconds / 4,
    // yaw 1 degree * sin(T * pi / 2), pitch 1 degree * sin(T * pi), as a
    // turn of the camera. Under a degree that is a slide of the picture:
    // focal (640 in the dash's 640x480) * angle.
    v->sway_x = v->sway_y = 0;
    if (v->noisy) {
        float t = seconds / 4, degree = PI / 180;
        const Placement *pl = &v->layout.frame;
        v->sway_x = -pl->sx * 640 * degree * r_sin(t * PI / 2);
        v->sway_y = pl->sy * 640 * degree * r_sin(t * PI);
    }
    // x87 at single precision meanwhile: fdiv and fsqrt take about half as long.
    u16 control, single;
    __asm__ volatile("fnstcw %0" : "=m"(control));
    single = control & ~0x300;
    __asm__ volatile("fldcw %0" ::"m"(single));
    // SSE: flush-to-zero (tiny results become 0, not a slow microcode step).
    u32 mxcsr, ftz;
    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    ftz = mxcsr | 0x8000;
    __asm__ volatile("ldmxcsr %0" ::"m"(ftz));
    u32 t0 = rdtsc();
    if (!v->icon && !v->builtin && v->orb_ok) scene_draw(v->orb_scene, add_mesh, spin, v);  // under an icon: not needed
    if (v->builtin && v->box.size > 0) icon_vertices(v, v->builtin);
    u32 t1 = rdtsc();
    __asm__ volatile("fldcw %0" ::"m"(control));
    __asm__ volatile("ldmxcsr %0" ::"m"(mxcsr));
    v->cycles_walk += t1 - t0;
    v->cpu_ms += KeTickCount - start;
    v->prepared = true;
}

// The orb or the icon in its place, as prepare() left it.
static void draw_icon(View *v)
{
    const GPU *gpu = v->gpu;
    u32 half = v->vram_address + v->fill * v->half_bytes;
    if (v->icon) {
        v->icon->draw(v->icon->context, gpu, &v->box, v->seconds);
        gpu->Disable(GPU_TEXTURE_2D);  // as the icon was asked to leave them
        gpu->Enable(GPU_BLEND);
        gpu->BlendFunc(GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
    }
    if (v->builtin && v->box.size > 0) {
        Builtin *b = v->builtin;
        u32 at = b->address + v->fill * b->half_bytes;
        for (u32 p = 0; p < b->part_count; p++) {
            gpu->VertexPointer(8, at + b->base[p] * 8);
            gpu->ColorPointer(8, at + b->base[p] * 8 + 4);
            gpu->DrawElements(GPU_TRIANGLES, b->parts[p].triangles * 3, b->parts[p].index);
        }
    }
    bool held = v->icon || v->builtin;  // an icon instead of the orb
    for (u32 i = 0; i < v->instance_count; i++) {
        const Instance *in = &v->instances[i];
        if (held || in->mesh >= v->mesh_count || in->role == PART_ARM) continue;
        const Mesh *m = &v->meshes[in->mesh];
        gpu->VertexPointer(8, half + in->base * 8);
        gpu->ColorPointer(8, half + in->base * 8 + 4);
        gpu->DrawElements(GPU_TRIANGLES, m->triangles * 3, m->index);
    }
    gpu->ColorPointer(0, 0);
    if (!held && v->orb_ok) sprite(v);  // the X in the orb
}

// seconds is used for the first frame; later ones were prepared at the time
// they are expected on screen (the last one's + the last interval).
bool view_begin(View *v, float seconds)
{
    const GPU *gpu = v->gpu;
    const Screen *s = v->screen;
    if (!v->prepared) prepare(v, seconds);
    v->prepared = false;

    u32 hidden = v->buffer[v->shown ^ 1];
    GPU_SURFACE target = { hidden, s->pitch, s->width, s->height, s->bpp, 0 };
    if (!gpu->BeginFrame(&target)) return false;
    gpu->Disable(GPU_BLEND);
    gpu->BindTexture(&v->background);
    gpu->Enable(GPU_TEXTURE_2D);
    gpu->Begin(GPU_QUADS);
    gpu->Color4ub(255, 255, 255, 255);
    gpu->TexCoord2f(0, 0), gpu->Vertex3f(0, 0, 0);
    gpu->TexCoord2f(1, 0), gpu->Vertex3f(s->width, 0, 0);
    gpu->TexCoord2f(1, 1), gpu->Vertex3f(s->width, s->height, 0);
    gpu->TexCoord2f(0, 1), gpu->Vertex3f(0, s->height, 0);
    gpu->End();
    gpu->Disable(GPU_TEXTURE_2D);
    gpu->Enable(GPU_BLEND);
    gpu->BlendFunc(GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
    // The orb as the dash draws it: shapes in scene order, no depth, blended.
    // All of it, the icon and the layers sway together (the noisy camera; on
    // the GPU, so the orb's kept vertices need not be computed again).
    // Opening and closing, a camera flight moving linearly as the dash's do
    // (xboxdash.xbe, Viewpoint: position lerped by (now - start) / time).
    // Opening, the menu comes from behind the camera: from 0.6 of its
    // distance out to it (the picture shrinks to size); closing, the same
    // back. Size is 1 / distance.
    // The distance eased in and out with a little overshoot
    // (easeInOutBack); the fade straight from the first frame (eased, it
    // would stay at 0 for the first third: a delay to the eye).
    float p = v->snapshot.pixels ? v->fade : 1, seen = p;
    if (p < 1) {
        const float c2 = 1.70158f * 1.525f;
        float x = 2 * p;
        p = x < 1 ? x * x * ((c2 + 1) * x - c2) / 2 : ((x - 2) * (x - 2) * ((c2 + 1) * (x - 2) + c2) + 2) / 2;
    }
    float zoom = 1 / (0.6f + 0.4f * p);
    p = seen;
    float cx = s->width / 2.0f, cy = s->height / 2.0f;
    float dx = (1 - zoom) * cx + v->sway_x, dy = (1 - zoom) * cy + v->sway_y;
    gpu->Transform(zoom, dx, dy);
    u32 t3 = rdtsc();
    draw_icon(v);
    v->cycles_draw += rdtsc() - t3;
    u8 in = (u8)(p * 255 + 0.5f);  // the layers' share (premultiplied: all four)
    if (p < 1) {  // the title's picture over what is drawn, as much as the menu is not in
        gpu->Transform(1, 0, 0);
        gpu->BindTexture(&v->snapshot);
        gpu->Enable(GPU_TEXTURE_2D);
        gpu->Begin(GPU_QUADS);
        gpu->Color4ub(255, 255, 255, 255 - in);
        gpu->TexCoord2f(0, 0), gpu->Vertex3f(0, 0, 0);
        gpu->TexCoord2f(1, 0), gpu->Vertex3f(s->width, 0, 0);
        gpu->TexCoord2f(1, 1), gpu->Vertex3f(s->width, s->height, 0);
        gpu->TexCoord2f(0, 1), gpu->Vertex3f(0, s->height, 0);
        gpu->End();
        gpu->Disable(GPU_TEXTURE_2D);
        gpu->Transform(zoom, dx, dy);
    }
    float x0 = v->frame_x, y0 = v->frame_y;
    float x1 = x0 + v->frame_layer.width, y1 = y0 + v->frame_layer.height;
    gpu->BlendFunc(GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA);  // the layer is premultiplied
    gpu->BindTexture(&v->frame_layer);
    gpu->Enable(GPU_TEXTURE_2D);
    gpu->Begin(GPU_QUADS);
    gpu->Color4ub(in, in, in, in);
    gpu->TexCoord2f(0, 0), gpu->Vertex3f(x0, y0, 0);
    gpu->TexCoord2f(1, 0), gpu->Vertex3f(x1, y0, 0);
    gpu->TexCoord2f(1, 1), gpu->Vertex3f(x1, y1, 0);
    gpu->TexCoord2f(0, 1), gpu->Vertex3f(x0, y1, 0);
    gpu->End();
    if (v->menu_ready) {  // the menu, as last drawn (premultiplied too)
        gpu->BindTexture(&v->menu_layer);
        gpu->Begin(GPU_QUADS);
        gpu->Color4ub(in, in, in, in);
        gpu->TexCoord2f(0, 0), gpu->Vertex3f(x0, y0, 0);
        gpu->TexCoord2f(1, 0), gpu->Vertex3f(x1, y0, 0);
        gpu->TexCoord2f(1, 1), gpu->Vertex3f(x1, y1, 0);
        gpu->TexCoord2f(0, 1), gpu->Vertex3f(x0, y1, 0);
        gpu->End();
    }
    gpu->Disable(GPU_TEXTURE_2D);
    v->straight_in = in;  // the menu's own paint, when drawn straight, moves and fades as the layers do
    gpu->BlendFunc(GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);  // for the menu's paint
    v->in_triangles = false;
    return true;
}

void view_noisy(View *v, bool on) { v->noisy = on; }

bool view_fade(View *v, float in)
{
    v->fade = in < 0 ? 0 : in > 1 ? 1 : in;
    return v->snapshot.pixels != NULL;
}

void view_icon(View *v, u32 kind, const OVERLAY_ICON *custom, u32 speed)
{
    v->speed = (speed ? speed : 100) / 100.0f;
    if (kind == v->icon_kind && custom == v->icon) return;
    Builtin *builtin = NULL;
    if (kind < ICON_KINDS && (icon_specs[kind].xip || icon_specs[kind].file)) {
        builtin = &v->builtins[kind];
        if (!builtin->tried) {
            // With little memory only the icon shown is kept.
            for (u32 i = 0; i < ICON_KINDS && free_kb() < VIEW_SPARE_KB; i++)
                if (i != kind) icon_free(v, &v->builtins[i]), v->builtins[i].tried = false;
            icon_load(v, kind, builtin);
        }
        if (!builtin->ok) builtin = NULL;
    }
    if (!builtin && !custom) orb_want(v);
    note("gpu view: icon %u%s%s", kind, custom ? " " : "", custom ? custom->name : builtin || kind == OVERLAY_ICON_ORB ? "" : " (orb)");
    v->icon_kind = kind, v->icon = custom, v->builtin = builtin;
    v->prepared = false;  // the prepared frame was for the last icon
}

void view_sink(void *context, const float *a0, const float *b0, const float *c0, u32 argb)
{
    View *v = context;
    float a[2] = { a0[0], a0[1] }, b[2] = { b0[0], b0[1] }, c[2] = { c0[0], c0[1] };
    if (v->onto >= 0) onto_face(v, a), onto_face(v, b), onto_face(v, c);  // on the button it is about
    if (!v->in_triangles) v->gpu->Begin(GPU_TRIANGLES), v->in_triangles = true, v->sink_color = ~argb;
    if (argb != v->sink_color) {
        u32 c2 = faded(v, argb);
        if (v->layer) {  // premultiplied, as the layer is blended
            u32 al = argb >> 24;
            c2 = al << 24 | ((argb >> 16 & 255) * al / 255) << 16 | ((argb >> 8 & 255) * al / 255) << 8 | (argb & 255) * al / 255;
        }
        color(v->gpu, c2), v->sink_color = argb;
    }
    if (v->layer) {  // into the layer: from the frame's corner, ss times the size
        float x0 = v->frame_x, y0 = v->frame_y, k = v->ss;
        track(v, (a[0] - x0) * k, (a[1] - y0) * k), track(v, (b[0] - x0) * k, (b[1] - y0) * k);
        track(v, (c[0] - x0) * k, (c[1] - y0) * k);
        v->gpu->Vertex2s(quarter((a[0] - x0) * k), quarter((a[1] - y0) * k));
        v->gpu->Vertex2s(quarter((b[0] - x0) * k), quarter((b[1] - y0) * k));
        v->gpu->Vertex2s(quarter((c[0] - x0) * k), quarter((c[1] - y0) * k));
        return;
    }
    v->gpu->Vertex2s(quarter(a[0]), quarter(a[1]));
    v->gpu->Vertex2s(quarter(b[0]), quarter(b[1]));
    v->gpu->Vertex2s(quarter(c[0]), quarter(c[1]));
}

bool view_menu_begin(View *v)
{
    const GPU *gpu = v->gpu;
    const GPU_TEXTURE *into = v->ss > 1 ? &v->menu_big : &v->menu_layer;
    if (!into->pixels) return false;
    GPU_SURFACE big = { into->address, into->pitch, into->width, into->height, 32, 1 };
    if (!gpu->BeginFrame(&big)) return false;
    if (!v->menu_ready) {  // all of it, from nothing
        gpu->ClearColor(0, 0, 0, 0);
        gpu->Clear(GPU_COLOR_BUFFER_BIT);
        for (int p = 0; p < VIEW_PARTS; p++) box_empty(v->part_box[p]);
    }
    gpu->Enable(GPU_BLEND);
    gpu->BlendFunc(GPU_ONE, GPU_ONE_MINUS_SRC_ALPHA);
    box_empty(v->dirty);
    v->layer = true, v->in_triangles = false, v->part = -1;
    return true;
}

// Before a part is drawn again: what it drew last time is cleared (and will
// be filtered down again, with what it draws now).
void view_menu_part(View *v, int part)
{
    if (v->part >= 0) box_union(v->dirty, v->part_box[v->part]);
    v->part = part >= 0 && part < VIEW_PARTS ? part : -1;
    if (v->part < 0) return;
    float *b = v->part_box[v->part];
    if (b[0] <= b[2]) {
        if (v->in_triangles) v->gpu->End(), v->in_triangles = false;
        box_union(v->dirty, b);
        int x0 = (int)b[0] - 2, y0 = (int)b[1] - 2, x1 = (int)b[2] + 3, y1 = (int)b[3] + 3;  // the filter's reach
        int k = (int)v->ss;
        v->gpu->Scissor(k * x0, k * y0, k * (x1 - x0), k * (y1 - y0));
        v->gpu->ClearColor(0, 0, 0, 0);
        v->gpu->Clear(GPU_COLOR_BUFFER_BIT);
    }
    box_empty(b);
}

bool view_menu_end(View *v)
{
    if (v->in_triangles) v->gpu->End(), v->in_triangles = false;
    view_menu_part(v, -1);
    v->layer = false;
    bool ok = v->gpu->EndFrame();
    if (v->ss <= 1) {  // drawn straight into the layer
    } else if (ok && v->menu_ready) {  // only what changed
        if (v->dirty[0] > v->dirty[2]) return true;
        int w = v->menu_layer.width, h = v->menu_layer.height;
        int r[4] = { (int)v->dirty[0] - 2, (int)v->dirty[1] - 2, (int)v->dirty[2] + 3, (int)v->dirty[3] + 3 };
        r[0] = r[0] < 0 ? 0 : r[0], r[1] = r[1] < 0 ? 0 : r[1], r[2] = r[2] > w ? w : r[2], r[3] = r[3] > h ? h : r[3];
        if (r[2] > r[0] && r[3] > r[1]) ok = downsample_rect(v, &v->menu_big, &v->menu_layer, r);
    } else if (ok) {
        ok = downsample(v, &v->menu_big, &v->menu_layer);
    }
    v->menu_ready = ok;
    return ok;
}

bool view_stuck(const View *v) { return v->failed >= 3; }

void view_end(View *v)
{
    if (v->in_triangles) v->gpu->End(), v->in_triangles = false;
    // The GPU draws this frame while the CPU computes the next one.
    v->gpu->Flush();
    prepare(v, v->seconds + (v->period > 0 ? v->period : 1 / 30.0f));
    if (!v->gpu->EndFrame()) {
        v->failed++;
        return;
    }
    v->failed = 0;
    v->shown ^= 1;
    screen_wait_vblank();  // shown at a blank: every frame then lasts whole refreshes (2 at 60 Hz now)
    screen_show(v->buffer[v->shown]);
    u32 now = KeTickCount;
    if (v->last_flip) v->period = (now - v->last_flip) / 1000.0f, v->frame_ms += now - v->last_flip;
    v->last_flip = now;
    if (++v->frames == 1) {
        v->last_log = KeTickCount, v->tsc_start = rdtsc();
        v->cycles_walk = v->cycles_draw = v->computed = 0;
    }
    if (KeTickCount - v->last_log >= 3000) {  // the average over about 3 s
        u32 per_ms = (rdtsc() - v->tsc_start) / (KeTickCount - v->last_log);  // counts a millisecond
        u32 n = v->frames - 1;  // the first frame only started the counters
        if (!per_ms || !n) per_ms = n = 1;
        if (log_timing) note("gpu view: %u frames, %u ms each (cpu %u ms: walk %u.%u for %u vertices; commands %u.%u), orb %u triangles",
             v->frames, v->frame_ms / v->frames, v->cpu_ms / v->frames, v->cycles_walk / n / per_ms,
             v->cycles_walk * 10 / n / per_ms % 10, v->computed / n, v->cycles_draw / n / per_ms,
             v->cycles_draw * 10 / n / per_ms % 10, v->orb_triangles);
        v->frames = v->frame_ms = v->cpu_ms = 0;
    }
}

// --- the pictures of the low-memory menu (lite.c) ----------------------------------

// The dash files a picture file was made from.
static void lite_key(u8 xips[3][16])
{
    static const char *const names[3] = { DASH_DATA "settings3.xip", DASH_DATA "default.xip", DASH_DATA "mainmenu5.xip" };
    for (int i = 0; i < 3; i++) {
        HANDLE f = file_open(names[i]);
        for (int k = 0; k < 16; k++) xips[i][k] = 0;
        if (f) file_read(f, 0, xips[i], 16);
        file_close(f);
    }
}

bool view_baked(u32 width, u32 height)
{
    static LiteHead h;
    u8 xips[3][16];
    if (!lite_head(NULL, &h, width, height)) return false;
    lite_key(xips);
    for (int i = 0; i < 48; i++)
        if (((u8 *)xips)[i] != ((u8 *)h.xips)[i]) return false;
    // our own model of the pad may come later than the first time
    return h.pictures[LITE_ICON + OVERLAY_ICON_PAD].w || !file_exists(VIEW_CACHE_DIR "\\pad.ovi");
}

typedef struct Bake { HANDLE file; u32 at; bool ok; LiteHead head; } Bake;

// The part of a layer that is not clear, within r (x0 y0 x1 y1), at (x, y) on the screen.
static void bake_picture(Bake *b, u32 index, const GPU_TEXTURE *t, const int *area, int x, int y)
{
    int width = (int)b->head.width - x, height = (int)b->head.height - y;  // the frame's layer goes a pixel past the screen
    int r[4] = { area[0], area[1], area[2] < width ? area[2] : width, area[3] < height ? area[3] : height };
    int lo[2] = { r[2], r[3] }, hi[2] = { r[0], r[1] };
    for (int j = r[1]; j < r[3]; j++) {
        const u32 *line = (const u32 *)t->pixels + j * t->width;
        for (int i = r[0]; i < r[2]; i++) {
            if (!line[i]) continue;
            if (i < lo[0]) lo[0] = i;
            if (i >= hi[0]) hi[0] = i + 1;
            if (j < lo[1]) lo[1] = j;
            if (j >= hi[1]) hi[1] = j + 1;
        }
    }
    if (hi[0] <= lo[0] || !b->ok) return;
    u32 w = hi[0] - lo[0], h = hi[1] - lo[1], used = 0, lines = LITE_BUFFER / (w * 4);
    b->head.pictures[index] = (LitePicture){ x + lo[0], y + lo[1], w, h, b->at };
    u32 *buffer = render_alloc(LITE_BUFFER);
    b->ok = buffer != NULL && lines;
    for (u32 j = 0; j < h && b->ok; j++) {
        copy(buffer + used * w, (const u32 *)t->pixels + (lo[1] + j) * t->width + lo[0], w * 4);
        if (++used < lines && j + 1 < h) continue;
        b->ok = file_write(b->file, b->at, buffer, used * w * 4);
        b->at += used * w * 4, used = 0;
    }
    if (buffer) render_free(buffer);
}

static bool bake_icons(View *v, Bake *b)
{
    const GPU *gpu = v->gpu;
    const Screen *s = v->screen;
    bool ok = orb_want(v);
    if (!ok) return false;
    float size = v->box.size * 1.2f;
    int x0 = (int)(v->box.x + v->box.size / 2 - size / 2), y0 = (int)(v->box.y + v->box.size / 2 - size / 2);
    int x1 = x0 + (int)size, y1 = y0 + (int)size;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > (int)s->width) x1 = s->width;
    if (y1 > (int)s->height) y1 = s->height;
    u32 w = x1 - x0, h = y1 - y0;
    GPU_TEXTURE big = { 0 }, small = { 0 };
    ok = gpu->TexImage2D(&small, GPU_RGBA8, w, h, NULL) && gpu->TexImage2D(&big, GPU_RGBA8, 2 * w, 2 * h, NULL);
    for (u32 kind = 0; ok && kind < ICON_KINDS; kind++) {
        view_icon(v, kind, NULL, 0);
        if (kind != OVERLAY_ICON_ORB && !v->builtin) continue;
        prepare(v, 0);
        GPU_SURFACE target = { big.address, big.pitch, big.width, big.height, 32, 1 };
        ok = gpu->BeginFrame(&target);
        if (!ok) break;
        gpu->Clear(GPU_COLOR_BUFFER_BIT);
        gpu->Enable(GPU_BLEND);
        gpu->BlendFunc(GPU_SRC_ALPHA, GPU_ONE_MINUS_SRC_ALPHA);
        gpu->Transform(2, -2 * x0, -2 * y0);
        draw_icon(v);
        ok = gpu->EndFrame() && downsample(v, &big, &small);
        int all[4] = { 0, 0, (int)w, (int)h };
        if (ok) bake_picture(b, LITE_ICON + kind, &small, all, x0, y0), ok = b->ok;
        if (v->builtin) icon_free(v, v->builtin);  // one at a time in memory
    }
    if (big.pixels) gpu->DeleteTexture(&big);
    if (small.pixels) gpu->DeleteTexture(&small);
    return ok;
}

// The menu's still parts, drawn once by the CPU for this size of screen.
// paint: the menu's own (the pods with their letters, LT and RT).
bool view_bake(u32 width, u32 height, void (*paint)(View *, const Screen *), bool (*stop)(void))
{
    Screen screen = { NULL, width * 4, width, height, 32 };
    View *v = ExAllocatePool(sizeof(View));
    Bake *b = ExAllocatePool(sizeof(Bake));
    char path[96];
    u32 t0 = KeTickCount;
    lite_path(path, width, height);
    dir_make(VIEW_CACHE_DIR);
    HANDLE file = v && b ? file_create(path) : NULL;
    if (!file) {
        if (v) ExFreePool(v);
        if (b) ExFreePool(b);
        return false;
    }
    *v = (View){ 0 };
    *b = (Bake){ file, sizeof(LiteHead), true };
    b->ok = file_write(file, 0, &b->head, sizeof b->head);  // no magic yet
    v->gpu = soft_gpu(stop), v->screen = &screen, v->speed = 1, v->onto = -1, v->part = -1, v->fade = 1, v->ss = 2;
    v->layout = cache_layout(width, height);
    orb_view(v);
    lite_key(b->head.xips);
    b->head.version = LITE_VERSION, b->head.width = width, b->head.height = height;
    HANDLE settings = file_open(DASH_DATA "settings3.xip");
    Xip xip;
    bool open = settings && xip_open(&xip, settings);
    bool ok = open && scene_batch(&xip, frame_meshes, &frame_camera, &v->layout.frame, &v->frame);
    if (ok) find_buttons(v, &xip), find_slots(v, &xip);
    if (open) xip_close(&xip);
    file_close(settings);
    ok = ok && v->have_buttons && v->slot_count && make_frame_layer(v) && v->menu_layer.pixels;

    // the frame, with what never changes on it
    int all[4] = { 0, 0, (int)v->frame_w, (int)v->frame_h };
    ok = ok && view_menu_begin(v);
    if (ok) {
        view_menu_part(v, 0);
        paint(v, &screen);
        ok = view_menu_end(v);
    }
    if (ok) {
        u32 *under = v->frame_layer.pixels;
        const u32 *over = v->menu_layer.pixels;
        for (u32 i = 0; i < v->frame_w * v->frame_h; i++) {
            u32 left = 255 - (over[i] >> 24), out = 0;
            if (!over[i]) continue;
            for (int k = 0; k < 32; k += 8) {
                u32 c = (over[i] >> k & 255) + (under[i] >> k & 255) * left / 255;
                out |= (c > 255 ? 255 : c) << k;
            }
            under[i] = out;
        }
        bake_picture(b, LITE_FRAME, &v->frame_layer, all, v->frame_x, v->frame_y);
    }
    // each menu button, plain and lit
    for (u32 i = 0; ok && i < 2 * v->slot_count; i++) {
        ok = view_menu_begin(v);
        if (!ok) break;
        view_menu_part(v, 0);  // what the last one drew goes
        view_slot(v, i / 2, i & 1);
        ok = view_menu_end(v);
        const float *p = v->part_box[0];
        int r[4] = { (int)p[0] - 2, (int)p[1] - 2, (int)p[2] + 3, (int)p[3] + 3 };
        r[0] = r[0] < 0 ? 0 : r[0], r[1] = r[1] < 0 ? 0 : r[1];
        r[2] = r[2] > all[2] ? all[2] : r[2], r[3] = r[3] > all[3] ? all[3] : r[3];
        if (ok) bake_picture(b, LITE_SLOT + i, &v->menu_layer, r, v->frame_x, v->frame_y);
    }
    b->head.slot_count = v->slot_count;
    for (u32 i = 0; i < v->slot_count; i++) {
        const typeof(v->slots[0]) *s = &v->slots[i];
        LiteSlot *o = &b->head.slots[i];
        o->x0 = s->x0, o->x1 = s->x1, o->y = s->y, o->h = s->h, o->focal = s->focal;
        for (int k = 0; k < 3; k++) o->origin[k] = s->origin[k], o->across[k] = s->across[k], o->down[k] = s->down[k];
    }
    u32 t1 = KeTickCount;
    GPU_TEXTURE *done[] = { &v->menu_big, &v->menu_layer, &v->frame_layer };
    for (int i = 0; i < 3; i++)
        if (done[i]->pixels) v->gpu->DeleteTexture(done[i]);
    ok = ok && b->ok && bake_icons(v, b) && b->ok;
    b->head.magic = LITE_MAGIC;  // written last: a file cut short is never read
    ok = ok && file_write(file, 0, &b->head, sizeof b->head);
    if (!ok) file_discard(file);
    file_close(file);
    note("menu pictures %ux%u %s: frame and buttons %u ms, icons %u ms, %u KB", width, height, ok ? "made" : "NOT made", t1 - t0,
         KeTickCount - t1, b->at / 1024);
    view_close(v);
    ExFreePool(b);
    return ok;
}
