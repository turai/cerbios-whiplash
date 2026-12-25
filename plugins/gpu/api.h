#pragma once
/* gpu.dll: a small drawing API on the NV2A for plugins (the overlay's
 * drawing; see gpu.c for how the GPU is borrowed). It is shaped like old OpenGL 1.x on purpose, so it reads like
 * code people (and models) already know; each call is named after its GL
 * twin without the gl prefix. Differences from GL are noted at the call.
 *
 * Find it with gpu_find() at passive level; NULL if gpu.dll is not loaded or
 * is another version.
 *
 * Only use it while the title is paused (its threads suspended, as the
 * overlay does): the GPU is the title's, and gpu.dll borrows it between two
 * of the title's own commands. A frame:
 *
 *     if (gpu->BeginFrame(&surface)) {
 *         gpu->ClearColor(1, 0.5f, 0, 1);
 *         gpu->Scissor(10, 10, 100, 100);
 *         gpu->Clear(GPU_COLOR_BUFFER_BIT);
 *         gpu->EndFrame();
 *     }
 *
 * Vertices are in surface pixels (x right, y down, z ignored for now), as
 * after glOrtho(0, width, height, 0, ...). Matrices and textures come next
 * (see the doc). */

#define GPU_DEVICE "\\Device\\Gpu"
#define GPU_VERSION 4  // 2: Transform; 3: Release; 4: Ready

#define GPU_COLOR_BUFFER_BIT 0x4000  // as GL_COLOR_BUFFER_BIT

// Begin modes, the GL values.
#define GPU_POINTS 0x0000
#define GPU_LINES 0x0001
#define GPU_LINE_LOOP 0x0002
#define GPU_LINE_STRIP 0x0003
#define GPU_TRIANGLES 0x0004
#define GPU_TRIANGLE_STRIP 0x0005
#define GPU_TRIANGLE_FAN 0x0006
#define GPU_QUADS 0x0007

// Enable/Disable.
#define GPU_BLEND 0x0BE2
#define GPU_TEXTURE_2D 0x0DE1

// Texture formats. RGBA8: 32-bit 0xAARRGGBB pixels, any size, rows as given.
// DXT1/3/5: the compressed blocks as stored (the dash's xip textures), sizes
// powers of two.
#define GPU_RGBA8 1
#define GPU_DXT1 2
#define GPU_DXT3 3
#define GPU_DXT5 4
#define GPU_RGB565 5          // 16-bit, any size, rows as given
#define GPU_RGBA8_SWIZZLED 6  // 0xAARRGGBB in the NV2A's swizzled order (as in .xbx files), powers of two

// BlendFunc factors, the GL values.
#define GPU_ZERO 0x0000
#define GPU_ONE 0x0001
#define GPU_SRC_COLOR 0x0300
#define GPU_ONE_MINUS_SRC_COLOR 0x0301
#define GPU_SRC_ALPHA 0x0302
#define GPU_ONE_MINUS_SRC_ALPHA 0x0303
#define GPU_DST_ALPHA 0x0304
#define GPU_ONE_MINUS_DST_ALPHA 0x0305
#define GPU_DST_COLOR 0x0306
#define GPU_ONE_MINUS_DST_COLOR 0x0307

// Where to draw: a linear picture in memory (the one on screen, usually).
typedef struct GPU_SURFACE {
    unsigned long address;  // physical
    unsigned long pitch;    // bytes per line
    unsigned long width, height;
    unsigned long bpp;      // 32 (X8R8G8B8), 16 (R5G6B5) or 15 (X1R5G5B5)
    unsigned long alpha;    // 32 bpp only: 1 keeps alpha (A8R8G8B8), to draw into an RGBA8 texture
} GPU_SURFACE;

// A texture made by TexImage2D (its memory is gpu.dll's until DeleteTexture).
typedef struct GPU_TEXTURE {
    void *pixels;           // uncached copy the GPU reads
    unsigned long address;  // physical
    unsigned long width, height, pitch, format;
} GPU_TEXTURE;

typedef struct GPU {
    unsigned long version;  // GPU_VERSION
    // Waits for the GPU to finish the title's commands and starts a frame on
    // the surface (like making a GL context current). False if the GPU does
    // not go idle or cannot be borrowed; then skip the frame.
    bool (*BeginFrame)(const GPU_SURFACE *target);
    // Hands the frame to the GPU, waits for it to finish and gives the GPU
    // back to the title as it was. False if the GPU did not finish in time.
    bool (*EndFrame)(void);

    void (*ClearColor)(float red, float green, float blue, float alpha);
    // The rectangle Clear fills. Unlike GL, y counts from the top and the
    // scissor is always on; BeginFrame sets it to the whole surface.
    void (*Scissor)(int x, int y, int width, int height);
    void (*Clear)(unsigned long mask);  // GPU_COLOR_BUFFER_BIT

    void (*Enable)(unsigned long capability);  // GPU_BLEND, GPU_TEXTURE_2D
    void (*Disable)(unsigned long capability);
    void (*BlendFunc)(unsigned long source, unsigned long destination);
    // Immediate mode, as glBegin/glColor4ub/glVertex3f/glEnd. Colour is per
    // vertex and stays until changed.
    void (*Begin)(unsigned long mode);  // GPU_TRIANGLES ...
    void (*End)(void);
    void (*Color4ub)(unsigned char red, unsigned char green, unsigned char blue, unsigned char alpha);
    void (*Vertex3f)(float x, float y, float z);

    // Copies pixels (NULL: leaves them undefined, fill texture->pixels) into
    // memory the GPU can read. False if out of memory or a bad size. Call it
    // outside BeginFrame/EndFrame; unlike GL the texture is a struct of yours.
    bool (*TexImage2D)(GPU_TEXTURE *texture, unsigned long format, unsigned long width, unsigned long height,
                       const void *pixels);
    void (*DeleteTexture)(GPU_TEXTURE *texture);
    void (*BindTexture)(const GPU_TEXTURE *texture);  // used when GPU_TEXTURE_2D is enabled
    // Texture coordinates 0..1 across the texture, like GL's normalized ones.
    void (*TexCoord2f)(float s, float t);

    // The fast way for many vertices: like glVertex2s, but x and y are in
    // QUARTER pixels (x * 4), z 0. One word each when called back to back
    // (Vertex3f takes about four), so use it for meshes and text.
    void (*Vertex2s)(short x4, short y4);

    // Many Vertex2s at once: each word is x4 | y4 << 16 (both 16-bit, in
    // quarter pixels). Copied straight into the command buffer.
    void (*Vertices2s)(const unsigned long *xy4, unsigned long count);

    // Like glFlush: the GPU starts on what was sent so far and the call
    // returns at once; the CPU can work meanwhile (EndFrame still waits).
    void (*Flush)(void);

    // Vertex arrays (as glVertexPointer, glColorPointer and glDrawElements,
    // with GPU addresses): the GPU reads the vertices itself, the CPU only
    // sends the indices. Memory for them from AllocMemory: write-combined
    // (write it in order, never read it back), *address is the GPU's.
    void *(*AllocMemory)(unsigned long bytes, unsigned long *address);
    void (*FreeMemory)(void *memory);
    // Positions: 2 shorts, x | y << 16, in quarter pixels (as Vertex2s).
    void (*VertexPointer)(unsigned long stride, unsigned long address);
    // Colours: 0xAARRGGBB words. Address 0: none (Color4ub's then).
    void (*ColorPointer)(unsigned long stride, unsigned long address);
    // count indices (16-bit, the array 4-byte aligned), outside Begin/End.
    void (*DrawElements)(unsigned long mode, unsigned long count, const unsigned short *indices);

    // Everything drawn from now on goes to scale * (x, y) + (dx, dy) pixels,
    // on the GPU (the composite matrix and viewport offset): like
    // glTranslatef(dx, dy) * glScalef(scale) in 2D, not adding up. Outside
    // Begin/End; BeginFrame sets 1, 0, 0.
    void (*Transform)(float scale, float dx, float dy);

    // Done drawing for now: gives back the command buffers (128 KB), which
    // the next BeginFrame allocates again. Outside BeginFrame/EndFrame.
    void (*Release)(void);

    // With the title paused: false when it was stopped in the middle of a
    // primitive (between its Begin and End). The GPU then refuses our state and
    // the frame fails: let the title run a little and pause it again.
    bool (*Ready)(void);
} GPU;

static inline const GPU *gpu_find(void)
{
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, GPU_DEVICE);
    if (!NT_SUCCESS(ObReferenceObjectByName(&name, 0, IoDeviceObjectType, NULL, (PVOID *)&device))) return NULL;
    const GPU *table = device->DeviceExtension ? *(const GPU **)device->DeviceExtension : NULL;
    ObfDereferenceObject(device);
    return table && table->version == GPU_VERSION ? table : NULL;
}
