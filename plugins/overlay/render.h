#pragma once
/* The cache renderer (the CPU paint's backdrop): reads the dash's xips,
 * walks their scenes, renders the frame and the orb in software and writes
 * the result as run-length rows. Plain C with no kernel headers, so the same
 * files also build on a PC (plugins/overlay/host/) to check the output.
 *
 * The caller provides memory and file access below. */

#ifndef NULL
#define NULL ((void *)0)
#endif

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

void *render_alloc(u32 bytes);  // NULL when out of memory
void render_free(void *block);
bool render_read(void *file, u32 offset, void *buffer, u32 length);
bool render_write(void *file, const void *buffer, u32 length);  // appends

// --- math (render.c) ----------------------------------------------------------

typedef struct Mat { float m[3][4]; } Mat;  // affine, rows
float r_sqrt(float x);
float r_sin(float x);
float r_cos(float x);
Mat mat_identity(void);
Mat mat_mul(const Mat *a, const Mat *b);
Mat mat_rotation(float x, float y, float z, float angle);  // axis-angle, as VRML
Mat mat_translation(float x, float y, float z);
Mat mat_scale(float x, float y, float z);
void mat_apply(const Mat *m, const float in[3], float out[3]);

// --- xip (xip.c) ---------------------------------------------------------------

typedef struct XipEntry { u32 offset, size, type; } XipEntry;
typedef struct Xip {
    void *file;
    u32 data_start, count, name_count;
    u8 *head;  // entries, name table, string pool (bytes 16..data_start)
} Xip;
bool xip_open(Xip *xip, void *file);
void xip_close(Xip *xip);
bool xip_find(const Xip *xip, const char *name, XipEntry *entry);  // case-insensitive
// A whole entry, NUL-terminated (render_free it).
char *xip_load(const Xip *xip, const char *name, u32 *size);

// One mesh's triangles as positions: 9 floats per triangle (render_free it).
// normals, if not NULL: the corners' normals the same way (render_free it),
// or NULL if the mesh has none (NORMPACKED3 after the position).
float *xip_mesh(const Xip *xip, const char *name, u32 *triangles, float **normals);
float *xip_mesh_uv(const Xip *xip, const char *name, u32 *triangles, float **normals, float **uvs);

// --- scene (scene.c) ----------------------------------------------------------

typedef void ShapeFn(void *context, const Mat *transform, const char *material, const char *mesh);
// Walks a .xap: calls shape() for every visible Shape with a mesh (DEF/USE resolved).
bool scene_walk(const char *text, ShapeFn *shape, void *context);
// The same, parsed once and walked many times; Spinners turn by spin(name)
// radians (NULL: not at all). The text must outlive the scene.
typedef float SpinFn(void *context, const char *spinner);
typedef struct Scene Scene;
Scene *scene_open(const char *text);
void scene_draw(Scene *scene, ShapeFn *shape, SpinFn *spin, void *context);
void scene_close(Scene *scene);
// Drops the shapes whose mesh keep() refuses, and the nodes left empty.
void scene_prune(Scene *scene, bool (*keep)(void *context, const char *mesh), void *context);

// --- raster (raster.c) ----------------------------------------------------------

typedef struct Material {
    const char *name;
    u32 rim, face;  // 0xAARRGGBB: edge-on colour, facing colour
} Material;
const Material *material_find(const char *name);

typedef struct Camera {
    float position[3], axis[3], angle, fov;  // a VRML Viewpoint
} Camera;

// Where a rendered scene lands on the screen: design pixels (1280x960
// scene render) -> screen pixels: x' = x0 + sx * x, y' = y0 + sy * y.
typedef struct Placement { float x0, sx, y0, sy; } Placement;

typedef struct Tri {
    float p[3][2];
    float depth;
    u32 argb;
} Tri;

typedef struct Batch {
    Tri *tris;
    u32 count, capacity;
} Batch;

// Projects one mesh (in its scene transform) into the batch, coloured by
// the material's rim/face falloff, culled behind the camera.
void batch_add(Batch *batch, const Camera *camera, const Placement *place, const Mat *transform, const float *mesh,
               u32 triangles, const Material *material);
void batch_sort(Batch *batch);  // far to near

// A band of the RGBA target: premultiplied 0xAARRGGBB, rows y0..y0+height.
typedef struct Band { u32 *pixels; u32 width, y0, height; } Band;
void band_clear(Band *band);
void band_draw(Band *band, const Batch *batch);
// The xbox4 sprite: swizzled A8R8G8B8 texture (size x size) mapped onto a
// disc at (cx, cy) radius r, texture window u0..u1, mirrored if asked.
void band_sprite(Band *band, const u8 *texels, u32 size, float cx, float cy, float r, float u0, float u1, bool mirror);

// --- the cache (cache.c) -------------------------------------------------------------

/* Renders the overlay's backdrop for a width x height screen from the two
 * xips and writes it to out: "OVC1", u32 width, u32 height, then per row a
 * u16 run count and runs of (u16 x, u16 n, n premultiplied ARGB pixels). */
bool cache_build(void *settings3, void *mainmenu5, void *out, u32 width, u32 height);

// What a live renderer (view.c) shares with the cache: the cameras, the orb's
// meshes, the layout and the batching of a scene (sorted, far to near).
extern const Camera frame_camera, orb_camera;
extern const char *const frame_meshes[], *const orb_meshes[];
bool scene_batch(const Xip *xip, const char *const *prefixes, const Camera *camera, const Placement *place,
                 Batch *batch);
typedef struct Layout {
    Placement frame, orb;
    float sprite_x, sprite_y, sprite_r, sprite_u0, sprite_u1;  // the xbox4 disc, mirrored
} Layout;
Layout cache_layout(u32 width, u32 height);
