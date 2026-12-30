// gpu: a small GL-1.x-shaped drawing API on the NV2A (api.h).
//
// How the GPU is borrowed. The title talks to the GPU through one DMA
// channel: a ring of commands in memory, read by the GPU's pusher from GET
// up to PUT (the PFIFO CACHE1 registers; xemu hw/xbox/nv2a/pfifo.c). With
// the title paused, the pusher drains to GET == PUT == P and stops. We then
// write our commands into a buffer of our own, end them with a jump back to
// P, and point GET at our buffer. The pusher runs our commands, jumps to P,
// sees GET == PUT again and stops: the title's ring is never written and
// GET/PUT end where the title left them.
//
// What our commands change is put back after the frame, so the title's D3D
// (which only sends state it thinks changed) finds the GPU as it left it:
//   - render state lives in PGRAPH registers (blend, control, combiners,
//     clip...): read before the frame, written back over MMIO after it;
//   - the composite matrix and viewport offset live in the transform
//     context: read through the RDI port, sent back as methods at the end;
//   - the target surface (format, pitch, clip, colour offset) comes back with
//     the rest of the state in the context switch, in xemu see find_title_target;
//   - the current vertex colour (immediate mode) cannot be read: it is left
//     white, which is what a vertex without a colour means in D3D.
// Drawing uses the fixed-function pipeline with an identity composite
// matrix, so vertices are surface pixels; no vertex program memory is used.
#include "gpu.h"
#include "../plugin.h"
#include "../highmem.h"

#define NV2A 0xFD000000u
#define REG(offset) (*(volatile u32 *)(NV2A + (offset)))
#define CACHE1_PUSH1 0x3204         // bit 8: the channel runs from DMA
#define CACHE1_STATUS 0x3214        // bit 4: CACHE1 is empty (every fetched method went to PGRAPH)
#define CACHE1_DMA_PUSH 0x3220      // bit 0: the pusher may run
#define CACHE1_DMA_INSTANCE 0x322C  // the pushbuffer's DMA object, in 16-byte units of RAMIN
#define CACHE1_DMA_PUT 0x3240
#define CACHE1_DMA_GET 0x3244
#define PGRAPH 0x400000
#define PGRAPH_FIFO (PGRAPH + 0x720)  // bit 0: PGRAPH takes methods
#define PGRAPH_STATUS (PGRAPH + 0x700)  // 0: PGRAPH is idle (nouveau's test)
#define PGRAPH_INTR (PGRAPH + 0x100)     // pending interrupts, write 1s to clear
#define PGRAPH_NSOURCE (PGRAPH + 0x108)  // why: the error kind
#define PGRAPH_INTR_EN (PGRAPH + 0x140)
#define PGRAPH_TRAPPED_ADDR (PGRAPH + 0x704)  // the method that raised it
#define PGRAPH_TRAPPED_DATA (PGRAPH + 0x708)
#define PGRAPH_RDI_INDEX (PGRAPH + 0x750)
#define PGRAPH_RDI_DATA (PGRAPH + 0x754)
#define RDI_XF_CONTEXT 0x17  // transform constants / fixed-function context
#define XF_COMPOSITE 0x00    // rows 0-3
#define XF_VIEWPORT_OFFSET 0x3B
#define XF_TEXTURE0_MATRIX 0x44  // rows 0x44-0x47
#define RAMIN 0x700000

// PGRAPH registers our methods change (xemu pgraph.c, the DEF_METHODs).
static const u16 saved_registers[] = {
    0x0FB4, 0x0FB8,                  // CSV0_D (transform mode, skinning, fog), CSV0_C (lighting)
    0x1804,                          // BLEND
    0x1864, 0x1868, 0x186C,          // CLEARRECTX/Y, COLORCLEARVALUE
    0x18C0, 0x18E0, 0x1900, 0x1920,  // combiner stage 0: alpha in/out, colour in/out
    0x1940, 0x1944, 0x1948,          // COMBINECTL, COMBINESPECFOG0/1 (final combiner)
    0x194C, 0x1950, 0x1958,          // CONTROL_0 (alpha test, depth, colour mask), _1 (stencil), _3 (fog, shading)
    0x1990,                          // SETUPRASTER (cull, polygon modes, two-side)
    0x199C,                          // SHADERPROG (texture stage modes)
    0x1A90, 0x1ABC,                  // ZCLIPMIN, ZCLIPMAX
    0x0FC0, 0x0FBC,                  // CSV1_A, CSV1_B (texgen)
    0x19BC, 0x19CC, 0x19DC, 0x19F4,  // stage 0: TEXADDRESS0, TEXCTL0_0, TEXCTL1_0, TEXFILTER0
    0x1A04, 0x1A14, 0x1A24,          // stage 0: TEXFMT0, TEXIMAGERECT0, TEXOFFSET0
};
#define SAVED_COUNT (sizeof saved_registers / sizeof *saved_registers)

// Kelvin (the 3D class) methods; D3D keeps it on subchannel 0.
#define SUBCHANNEL 0
#define NV097_WAIT_FOR_IDLE 0x110
#define NV097_SET_CONTEXT_DMA_A 0x184       // textures (B, 0x188, is not used here)
#define NV097_SET_CONTEXT_DMA_COLOR 0x194   // then ZETA 0x198
#define NV097_SET_CONTEXT_DMA_VERTEX_A 0x19C
#define NV097_SET_SURFACE_CLIP_HORIZONTAL 0x200
#define NV097_SET_WINDOW_CLIP_TYPE 0x2B4        // 0: draw inside the rectangles
#define NV097_SET_WINDOW_CLIP_HORIZONTAL 0x2C0  // 8 rectangles: xmin | xmax << 16 (inclusive); VERTICAL at 0x2E0
#define NV097_SET_SURFACE_FORMAT 0x208  // then PITCH 0x20C, COLOR_OFFSET 0x210
#define NV097_SET_COMBINER_ALPHA_ICW 0x260
#define NV097_SET_COMBINER_SPECULAR_FOG_CW0 0x288  // then CW1
#define NV097_SET_CONTROL0 0x290  // stencil writes 1, float depth 1 << 12, W buffer 1 << 16, texture perspective 1 << 20, YUV textures 1 << 28
#define NV097_SET_FOG_ENABLE 0x2A4
#define NV097_SET_ALPHA_TEST_ENABLE 0x300
#define NV097_SET_BLEND_ENABLE 0x304
#define NV097_SET_CULL_FACE_ENABLE 0x308
#define NV097_SET_DEPTH_TEST_ENABLE 0x30C
#define NV097_SET_LIGHTING_ENABLE 0x314
#define NV097_SET_SKIN_MODE 0x328
#define NV097_SET_STENCIL_TEST_ENABLE 0x32C
#define NV097_SET_BLEND_FUNC_SFACTOR 0x344  // then DFACTOR 0x348
#define NV097_SET_BLEND_EQUATION 0x350
#define NV097_SET_COLOR_MASK 0x358
#define NV097_SET_DEPTH_MASK 0x35C
#define NV097_SET_SHADE_MODE 0x37C
#define NV097_SET_FRONT_POLYGON_MODE 0x38C  // then BACK 0x390
#define NV097_SET_CLIP_MIN 0x394            // then MAX 0x398
#define NV097_SET_SPECULAR_ENABLE 0x3B8
#define NV097_SET_COMPOSITE_MATRIX 0x680
#define NV097_SET_TEXTURE_MATRIX 0x6C0  // stage 0: 16 words
#define NV097_SET_TEXGEN_S 0x3C0        // stage 0: S T R Q at 0x3C0..0x3CC
#define NV097_SET_VIEWPORT_OFFSET 0xA20
#define NV097_SET_COMBINER_ALPHA_OCW 0xAA0
#define NV097_SET_COMBINER_COLOR_ICW 0xAC0
#define NV097_SET_VERTEX3F 0x1500
#define NV097_SET_VERTEX_DATA2S 0x1900  // attribute 0 (position): 2 shorts, ends a vertex
#define NV097_SET_VERTEX4F 0x1518
#define NV097_SET_DIFFUSE_COLOR4UB 0x156C
#define NV097_SET_TEXCOORD0_2F 0x1590
#define NV097_SET_TEXTURE_OFFSET 0x1B00  // stage 0; then FORMAT 0x1B04, ADDRESS 0x1B08, CONTROL0 0x1B0C, CONTROL1 0x1B10, FILTER 0x1B14
#define NV097_SET_TEXTURE_CONTROL0 0x1B0C
#define NV097_SET_TEXTURE_IMAGE_RECT 0x1B1C
#define NV097_SET_LIGHT_TWO_SIDE_ENABLE 0x17C4
#define NV097_SET_BEGIN_END 0x17FC
#define NV097_SET_COLOR_CLEAR_VALUE 0x1D90
#define NV097_CLEAR_SURFACE 0x1D94
#define NV097_SET_CLEAR_RECT_HORIZONTAL 0x1D98  // then VERTICAL 0x1D9C
#define NV097_SET_COMBINER_COLOR_OCW 0x1E40
#define NV097_SET_COMBINER_CONTROL 0x1E60
#define NV097_SET_SHADER_STAGE_PROGRAM 0x1E70
#define NV097_SET_TRANSFORM_EXECUTION_MODE 0x1E94
#define NV097_INVALIDATE_VERTEX_CACHE_FILE 0x1710
#define NV097_SET_POINT_SMOOTH_ENABLE 0x031C  // then LINE 0x320, POLY 0x324 (D3D's EDGEANTIALIAS)
#define NV097_SET_POLY_OFFSET_POINT_ENABLE 0x0330  // then LINE 0x334, FILL 0x338
#define NV097_SET_STIPPLE_CONTROL 0x147C
#define NV097_SET_LOGIC_OP_ENABLE 0x17BC
#define NV097_SET_ANTI_ALIASING_CONTROL 0x1D7C
#define NV097_SET_VERTEX_DATA_ARRAY_OFFSET 0x1720  // + 4 * slot
#define NV097_SET_VERTEX_DATA_ARRAY_FORMAT 0x1760  // + 4 * slot: type, size << 4, stride << 8
#define ARRAY_TYPE_UB_D3D 0x0  // bytes B G R A (a 0xAARRGGBB word)
#define ARRAY_TYPE_F 0x2
#define ARRAY_TYPE_S32K 0x5  // shorts, as they are
#define NV097_ARRAY_ELEMENT16 0x1800  // two indices: low, high
#define NV097_ARRAY_ELEMENT32 0x1808
#define CLEAR_COLOR_ARGB 0xF0
#define FORMAT_PITCH (1u << 8)
#define GL_FUNC_ADD 0x8006

// Register combiner inputs (xemu pgraph/psh_regs.h): register | channel | mapping.
#define RC_ZERO 0x0
#define RC_V0 0x4  // the vertex colour
#define RC_T0 0x8
#define RC_R0 0xC
#define RC_ALPHA 0x10
#define RC_INVERT 0x20  // 1 - x

#define BUFFER_BYTES 65536
#define BUFFER_WORDS (BUFFER_BYTES / 4)
#define RESERVE_WORDS 96  // for the end of the frame: matrix restore, the title's objects and the jump back
#define IDLE_TIMEOUT_MS 500

int _fltused;  // the compiler's marker for x87 use (no C runtime here)

// Our commands: two buffers in one write-combined block (writes go out in
// bursts; uncached, each word was a bus write of its own: ~70 ms a frame on
// hardware). The CPU fills one while the GPU runs the other.
static volatile u32 *memory;  // both buffers; NULL until a frame needs them (memory_ready, Release)
static u32 memory_physical;
static volatile u32 *buffer;  // the one being filled
static u32 buffer_physical;
static u32 used;  // words in buffer
static bool pending;  // the other buffer was started and is not known done
static u32 run_count;  // Vertex2s: the open run's count
static bool in_frame, in_begin, overflow, failed, draw_ready, arrays_sent;
static u32 frames, words_run, frame_start;
static GPU_SURFACE target;
static u32 color_format, clear_value;
static int scissor_x, scissor_y, scissor_w, scissor_h;
static bool blend;
static u32 blend_source = GPU_ONE, blend_destination = GPU_ZERO;
static bool blend_sent;
static bool texturing, texture_sent;
static const GPU_TEXTURE *bound;
static u32 title_put;  // P: where the title's commands stop
static u32 saved[SAVED_COUNT];
static u32 saved_composite[16], saved_viewport_offset[4], saved_texture_matrix[16];
static u32 dma_base, dma_limit;

// --- the command buffer ---------------------------------------------------------

static bool run(void);
static u32 run_header = ~0u;  // Vertex2s: index of the open run's header in buffer, or none

// A method header for count words; a full buffer is run first (the GPU
// keeps its state, so a frame may span many runs, even inside Begin/End).
static void method(u32 method, u32 count)
{
    run_header = ~0u;  // anything else ends a Vertex2s run
    if (used + 1 + count > BUFFER_WORDS - RESERVE_WORDS) {
        if (failed || 1 + count > BUFFER_WORDS - RESERVE_WORDS || !run()) {
            overflow = true;
            return;
        }
    }
    overflow = false;
    buffer[used++] = count << 18 | SUBCHANNEL << 13 | method;
}

static bool finish(void);

static void word(u32 value)
{
    if (!overflow) buffer[used++] = value;
}

static void method1(u32 m, u32 value)
{
    method(m, 1);
    word(value);
}

static u32 bits(float f)
{
    union { float f; u32 u; } v = { f };
    return v.u;
}

// Words past the reserve, for the end of a frame only.
static void tail(u32 value)
{
    buffer[used++] = value;
}

// --- the channel -----------------------------------------------------------------

static u32 now_ms(void)
{
    return KeTickCount;  // milliseconds since boot
}

static void sleep_ms(u32 ms)
{
    LARGE_INTEGER interval = { .QuadPart = -(LONGLONG)ms * 10000 };
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

// While our commands run, PGRAPH's interrupt is off: an error our commands
// raise would otherwise reach the title's handler (on hardware the dash
// halted). PGRAPH waits on a pending error; we log it and clear it.
static bool masked;
static u32 saved_intr_en;
static u32 frame_errors;  // in this frame: then it is a failed one (EndFrame)
static u32 bad_frames;    // since the title started
/* The GPU refused a frame: no more until the title has run (Release). An overlay that drew
 * on, tens of thousands of refused vertices, locked the console up (.29, 2026-12-30). */
static bool refused;

// What the GPU was in the middle of when a frame began, for the log: after an
// opening whose frames fail, against one that worked.
static const u32 state_registers[] = {
    0x400144, 0x400148, 0x40014C,  // PGRAPH: context control, user (channel, subchannel), the object's class
    0x400764, 0x400108,            // PGRAPH: the FIFO interface, the last error's source
    0x3250, 0x3254, 0x3280,        // CACHE1: puller, its subchannel, the engines
};
#define STATES (sizeof state_registers / sizeof *state_registers)
static u32 state[STATES], state_intr, state_ms;
static bool first_frame = true;  // of an opening (since Release)

static void note_state(const char *what)
{
    note("%s, tick %x: control %x user %x class %x st2 %x nsource %x pull %x %x engines %x intr %x", what, state_ms, state[0], state[1],
         state[2], state[3], state[4], state[5], state[6], state[7], state_intr);
}

static void check_errors(void)
{
    u32 intr = REG(PGRAPH_INTR);
    if (!intr) return;
    if (frame_errors++ < 4 && bad_frames < 12)
        note("PGRAPH interrupt %x (nsource %x) at method %x data %x", intr, REG(PGRAPH_NSOURCE),
             REG(PGRAPH_TRAPPED_ADDR), REG(PGRAPH_TRAPPED_DATA));
    REG(PGRAPH_INTR) = intr;
    REG(PGRAPH_FIFO) |= 1u;
}

// Waits until the pusher has read everything up to PUT and the GPU has
// carried it all out. xemu runs each method as it is read, so GET == PUT is
// enough there; the hardware's CACHE1 and PGRAPH are still busy after it.
static bool busy(void)
{
    return REG(CACHE1_DMA_GET) != REG(CACHE1_DMA_PUT) || !(REG(CACHE1_STATUS) & 0x10) || REG(PGRAPH_STATUS) ||
           (masked && REG(PGRAPH_INTR));
}

static bool wait_idle(void)
{
    u32 start = now_ms();
    while (busy()) {
        if (masked) check_errors();
        u32 waited = now_ms() - start;
        if (waited > IDLE_TIMEOUT_MS) return false;
        if (waited < 50) KeStallExecutionProcessor(10);  // a frame's work: poll (the title is paused)
        else sleep_ms(1);
    }
    return true;
}

// The pushbuffer's DMA object: GET, PUT and jump targets are offsets in it.
static bool read_dma_object(void)
{
    u32 instance = (REG(CACHE1_DMA_INSTANCE) & 0xFFFF) << 4;
    volatile u32 *object = (volatile u32 *)(NV2A + RAMIN + instance);
    u32 flags = object[0], limit = object[1], frame = object[2];
    dma_base = (frame & 0xFFFFF000) | (flags >> 20 & 0xFFF);
    dma_limit = limit;
    static bool told;
    if (!told) {
        told = true;
        note("pushbuffer DMA object at ramin %x: flags %x limit %x frame %x -> base %x", instance, flags, limit,
             frame, dma_base);
    }
    dma_base &= 0x0FFFFFFF;
    return memory_physical >= dma_base && memory_physical + 2 * BUFFER_BYTES - dma_base <= dma_limit;
}

// A row of the transform context, x y z w (RDI returns them w first).
static void read_xf_row(u32 row, u32 *out)
{
    REG(PGRAPH_RDI_INDEX) = RDI_XF_CONTEXT << 16 | (row * 4) << 2;
    for (int i = 3; i >= 0; i--) out[i] = REG(PGRAPH_RDI_DATA);
}

static u32 saved_value(u16 reg)
{
    for (u32 i = 0; i < SAVED_COUNT; i++)
        if (saved_registers[i] == reg) return saved[i];
    return 0;
}

static void save_state(void)
{
    for (u32 i = 0; i < SAVED_COUNT; i++) saved[i] = REG(PGRAPH + saved_registers[i]);
    for (u32 row = 0; row < 4; row++) read_xf_row(XF_COMPOSITE + row, &saved_composite[row * 4]);
    read_xf_row(XF_VIEWPORT_OFFSET, saved_viewport_offset);
    for (u32 row = 0; row < 4; row++) read_xf_row(XF_TEXTURE0_MATRIX + row, &saved_texture_matrix[row * 4]);
}

// With the GPU idle: the registers back as they were, PGRAPH held meanwhile.
static void restore_registers(void)
{
    u32 fifo = REG(PGRAPH_FIFO);
    REG(PGRAPH_FIFO) = fifo & ~1u;
    for (u32 i = 0; i < SAVED_COUNT; i++) REG(PGRAPH + saved_registers[i]) = saved[i];
    REG(PGRAPH_FIFO) = fifo;
}

// --- frames ------------------------------------------------------------------------

static void Scissor(int x, int y, int width, int height)
{
    scissor_x = x, scissor_y = y, scissor_w = width, scissor_h = height;
}

// --- the title's whole graphics state --------------------------------------------
// Saved and put back with the hardware's own context switch, as D3D does on a
// channel switch (mphal.cpp HalGrUnloadChannelContext / HalGrLoadChannelContext):
// CTX_POINTER, then WRITE_OUT or READ_IN, into the channel's own context block in
// RAMIN (GRCTXCMN + GRCTX3D + GRCTXPIPE, 0x36B0 bytes: vertex arrays at 0x62C,
// vertex program at 0x1A9C, transform constants at 0x231C). No memory of ours.
// Checked on .27 (2026-12-19): a write-out, other methods, a read-in and a
// write-out again differ only in two words of 2D clip RAM. A blind read of all
// PGRAPH registers hangs the bus: read only known ones.
#define PGRAPH_DEBUG_0 (PGRAPH + 0x080)
#define PGRAPH_DEBUG_1 (PGRAPH + 0x084)
#define PGRAPH_CTX_CONTROL (PGRAPH + 0x144)
#define PGRAPH_CTX_USER (PGRAPH + 0x148)
#define PGRAPH_FFINTFC_ST2 (PGRAPH + 0x764)
#define PGRAPH_CTX_TABLE (PGRAPH + 0x780)
#define PGRAPH_CTX_POINTER (PGRAPH + 0x784)
#define PGRAPH_CTX_TRIGGER (PGRAPH + 0x788)  // bit 0 READ_IN, bit 1 WRITE_OUT
#define RDI_FD_CTRL 0x3D
#define CTX_CSV0_D 0x618

enum { CTX_UNKNOWN, CTX_ON, CTX_OFF };
static u32 ctx_mode, ctx_pointer;
static bool ctx_saved;

static bool graph_idle(void)
{
    for (u32 i = 0; i < 100000; i++) {  // 1 s
        if (!REG(PGRAPH_STATUS)) return true;
        KeStallExecutionProcessor(10);
    }
    return false;
}

// The live state into the context block.
static bool ctx_write_out(void)
{
    u32 fifo = REG(PGRAPH_FIFO);
    REG(PGRAPH_FIFO) = fifo & ~1u;
    bool ok = graph_idle();
    if (ok) {
        REG(PGRAPH_CTX_POINTER) = ctx_pointer;
        REG(PGRAPH_CTX_TRIGGER) = 2;
        ok = graph_idle();
    }
    REG(PGRAPH_FIFO) = fifo;
    return ok;
}

// The context block back into the live state, after D3D's FD workaround.
static bool ctx_read_in(void)
{
    u32 fifo = REG(PGRAPH_FIFO), control = REG(PGRAPH_CTX_CONTROL), user = REG(PGRAPH_CTX_USER);
    REG(PGRAPH_FIFO) = fifo & ~1u;
    bool ok = graph_idle();
    if (ok) {
        REG(PGRAPH_DEBUG_0) = 7u << 16;  // reset IDX, VTX and CAS state
        (void)REG(PGRAPH_DEBUG_0);
        REG(PGRAPH_DEBUG_0) = 0;
        (void)REG(PGRAPH_DEBUG_0);
        REG(PGRAPH_RDI_INDEX) = RDI_FD_CTRL << 16;
        for (int i = 0; i < 15; i++) REG(PGRAPH_RDI_DATA) = 0;
        REG(PGRAPH_DEBUG_1) |= 1u << 24;  // invalidate the texture cache
        REG(PGRAPH_CTX_POINTER) = ctx_pointer;
        REG(PGRAPH_CTX_TRIGGER) = 1;
        ok = graph_idle();
        REG(PGRAPH_CTX_USER) = user;
        REG(PGRAPH_CTX_CONTROL) = control;
        REG(PGRAPH_FFINTFC_ST2) &= 0xCFFFFFFF;
    }
    REG(PGRAPH_FIFO) = fifo;
    return ok;
}

// At the start of a frame, the GPU idle. The first time: is the context switch
// real here (it writes CSV0_D out) and the pointer the table's channel 0?
static void ctx_save(void)
{
    ctx_saved = false;
    if (ctx_mode == CTX_OFF) return;
    if (ctx_mode == CTX_UNKNOWN) {
        u32 table = REG(PGRAPH_CTX_TABLE) & 0xFFFF;
        ctx_pointer = REG(PGRAPH_CTX_POINTER) & 0xFFFF;
        ctx_mode = CTX_OFF;
        if (!ctx_pointer || ctx_pointer != REG(RAMIN + (table << 4))) {
            note("context switch: pointer %x is not channel 0's (%x): registers only", ctx_pointer,
                 REG(RAMIN + (table << 4)));
            return;
        }
        u32 live = REG(PGRAPH + 0x0FB4), slot = RAMIN + (ctx_pointer << 4) + CTX_CSV0_D, old = REG(slot);
        REG(slot) = ~live;
        if (!ctx_write_out() || REG(slot) != live) {
            note("context switch: not real here (csv0_d %x, written %x): registers only", live, REG(slot));
            REG(slot) = old;
            return;
        }
        note("context switch: saves the title's state at ramin %x", ctx_pointer << 4);
        ctx_mode = CTX_ON;
        ctx_saved = true;
        return;
    }
    ctx_saved = ctx_write_out();
    if (!ctx_saved) note("context switch: write-out timed out");
}

static void ctx_restore(void)
{
    if (ctx_saved && !ctx_read_in()) note("context switch: read-in timed out");
    ctx_saved = false;
}

/* Only xemu has no context switch, and it keeps the title's target where nothing
 * can read it. A title paused in the middle of a frame went on drawing into our
 * last target: one black frame after the overlay closed (NFS Underground 2,
 * 2026-12-24). The commands that set it are still in the title's ring: we take the
 * last one of each kind, looking back from P, and send them again after our frame. */
#define RING_SEARCH (0x100000 / 4)  // words
#define TARGET_COMMANDS 5
static const u32 target_commands[TARGET_COMMANDS] = {
    2 << 18 | NV097_SET_SURFACE_CLIP_HORIZONTAL,  // and _VERTICAL
    1 << 18 | NV097_SET_SURFACE_FORMAT, 1 << 18 | 0x20C, 1 << 18 | 0x210, 1 << 18 | 0x214,  // PITCH, COLOR_OFFSET, ZETA_OFFSET
};
static u32 title_target[TARGET_COMMANDS][2], searched_put = ~0u;
static bool title_target_found;

static void find_title_target(void)
{
    if (title_put == searched_put) return;
    searched_put = title_put;
    const volatile u32 *at = (const volatile u32 *)(0x80000000u | (dma_base + title_put)) - 2;
    u32 missing = (1u << TARGET_COMMANDS) - 1;
    for (u32 n = 0; missing && n < RING_SEARCH; n++) {
        at--;
        if ((!n || ((u32)at & 0xFFF) == 0xFFC) && !MmIsAddressValid((PVOID)at)) break;
        for (u32 i = 0; i < TARGET_COMMANDS; i++)
            if (missing >> i & 1 && *at == target_commands[i]) missing &= ~(1u << i), title_target[i][0] = at[1], title_target[i][1] = at[2];
    }
    title_target_found = !missing;
    if (frames < 3) note("the title draws into %x (pitch %x, format %x, missing %x)", title_target[3][0], title_target[2][0], title_target[1][0], missing);
}

static bool reaches_high_memory(void);
static bool can_widen(void);
static bool widen(void);
static void widen_end(void);
static bool wide;       // this frame draws through the widened object
static bool stay_wide;  // xemu only (EndFrame)

// Above the low 4 MB (titles expect that to be theirs), write-combined:
// not cached, so the GPU reads what we wrote after an sfence.
static bool memory_ready(void)
{
    if (memory) return true;
    memory = MmAllocateContiguousMemoryEx(2 * BUFFER_BYTES, 0x400000, 0x3FFFFFF, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!memory && reaches_high_memory() && (memory = high_memory(2 * BUFFER_BYTES, PAGE_READWRITE | PAGE_WRITECOMBINE))) {
        memory_physical = (u32)MmGetPhysicalAddress((PVOID)memory);
        if (!read_dma_object()) {  // the pushbuffer's own object has its own limit
            note("the pushbuffer ends at %x: no command buffers at %x", dma_limit, memory_physical);
            MmFreeContiguousMemory((PVOID)memory);
            memory = NULL;
        }
    }
    if (!memory) {
        note("no memory for the command buffers");
        return false;
    }
    memory_physical = (u32)MmGetPhysicalAddress((PVOID)memory);
    buffer = memory, buffer_physical = memory_physical;
    return true;
}

// The handles every D3D gives its DMA objects over all of memory (CDevice's start).
#define HANDLE_ALL 3u    // textures and vertices
#define HANDLE_COLOR 9u  // the target
#define HANDLE_ZETA 0xAu
#define HANDLE_SPARE 0xBu  // made like the others, bound to nothing

static void bind_objects(void (*put)(u32), u32 all, u32 color, u32 zeta)
{
    put(1 << 18 | SUBCHANNEL << 13 | NV097_WAIT_FOR_IDLE), put(0);
    put(1 << 18 | SUBCHANNEL << 13 | NV097_SET_CONTEXT_DMA_A), put(all);
    put(2 << 18 | SUBCHANNEL << 13 | NV097_SET_CONTEXT_DMA_COLOR), put(color), put(zeta);
    put(1 << 18 | SUBCHANNEL << 13 | NV097_SET_CONTEXT_DMA_VERTEX_A), put(all);
}

static bool BeginFrame(const GPU_SURFACE *surface)
{
    if (in_frame || refused || !memory_ready()) return false;
    if (!(REG(CACHE1_PUSH1) & 0x100)) {
        note("the channel is not in DMA mode");
        return false;
    }
    if (!read_dma_object()) {
        note("our buffer at %x is outside the pushbuffer's DMA object", memory_physical);
        return false;
    }
    u32 t0 = now_ms();
    if (!wait_idle()) {
        note("the GPU did not go idle (get %x put %x cache1 %x pgraph %x)", REG(CACHE1_DMA_GET), REG(CACHE1_DMA_PUT), REG(CACHE1_STATUS), REG(PGRAPH_STATUS));
        return false;
    }
    if (!can_widen()) {
        note("the title's GPU objects changed: no frame");  // what we draw with may lie above their limit
        return false;
    }
    title_put = REG(CACHE1_DMA_PUT);
    frame_start = now_ms();
    for (u32 i = 0; i < STATES; i++) state[i] = REG(state_registers[i]);
    state_intr = REG(PGRAPH_INTR), state_ms = KeTickCount;
    if (first_frame) note_state("opening");
    first_frame = false;
    frame_errors = 0;
    save_state();
    ctx_save();
    wide = widen();
    if (ctx_mode == CTX_OFF) find_title_target();
    if (frames < 3) note("idle after %u ms at %x; blend %x control0 %x csv0_d %x", now_ms() - t0, title_put, saved[2],
                         saved[13], saved[0]);

    target = *surface;
    color_format = target.bpp == 32 ? (target.alpha ? 0x8 : 0x4) : target.bpp == 16 ? 0x3 : 0x1;  // X8R8G8B8, R5G6B5, X1R5G5B5
    u32 zeta_format = target.bpp == 32 ? 2 : 1;                             // Z24S8, Z16 (not used)
    used = words_run = 0;
    overflow = failed = in_begin = draw_ready = blend_sent = texture_sent = arrays_sent = false;
    in_frame = true;
    Scissor(0, 0, target.width, target.height);

    if (wide) bind_objects(word, HANDLE_SPARE, HANDLE_SPARE, HANDLE_SPARE);
    method(NV097_SET_SURFACE_CLIP_HORIZONTAL, 2);
    word(target.width << 16);
    word(target.height << 16);
    // The window clip too: the title's D3D leaves it at its screen, and the
    // hardware (not xemu) clips to it, so a target bigger than the screen
    // (the overlay's supersampled layers) was drawn only in its top left.
    method1(NV097_SET_WINDOW_CLIP_TYPE, 0);
    method(NV097_SET_WINDOW_CLIP_HORIZONTAL, 8);
    for (int i = 0; i < 8; i++) word(i ? 0 : (target.width - 1) << 16);
    method(NV097_SET_WINDOW_CLIP_HORIZONTAL + 0x20, 8);
    for (int i = 0; i < 8; i++) word(i ? 0 : (target.height - 1) << 16);
    method(NV097_SET_SURFACE_FORMAT, 3);
    word(color_format | zeta_format << 4 | FORMAT_PITCH);
    word(target.pitch << 16 | target.pitch);
    word(target.address);
    return true;
}

/* The title fills a big primitive over several kicks (D3D starts the GPU
 * whenever a piece of its ring is full), so it can be paused with one begun and
 * not ended. PGRAPH keeps the last method it was given in FFINTFC_ST2 (bits
 * 0-12). On .29 in 302 openings of the dash that was SET_COLOR_CLEAR_VALUE in
 * all 300 good ones and ARRAY_ELEMENT16 in both the GPU refused (2026-12-23).
 * A last method of BEGIN_END itself may be either: taken as an end (EndFrame
 * still tells a refused frame). xemu does not keep the method: always ready. */
static bool Ready(void)
{
    if (in_frame || !wait_idle()) return true;  // BeginFrame tells
    u32 last = REG(PGRAPH_FFINTFC_ST2) & 0x1FFC;
    return !((last >= 0x1500 && last < 0x1600) ||   // immediate vertices, colours, coordinates
             (last >= 0x1800 && last < 0x1820) ||   // indices, DRAW_ARRAYS, INLINE_ARRAY
             (last >= 0x1880 && last < 0x1B00));    // vertex data by attribute
}

// Starts buffer[0..used) plus a jump back to the title's P, once the run
// before it is done, and switches to the other buffer. The GPU keeps the
// state our commands set; used starts again at 0.
static bool run(void)
{
    tail(0x20000000 | title_put);  // jump (old style: the offset in the low 29 bits)
    __asm__ volatile("sfence" ::: "memory");  // our write-combined words (and the caller's textures) out
    if (!finish()) return false;
    if (frames < 3) note("run %u words", used);
    saved_intr_en = REG(PGRAPH_INTR_EN);
    REG(PGRAPH_INTR_EN) = 0;
    masked = true;
    REG(CACHE1_DMA_PUSH) &= ~1u;  // hold the pusher while GET moves
    REG(CACHE1_DMA_GET) = buffer_physical - dma_base;
    REG(CACHE1_DMA_PUSH) |= 1u;
    pending = true;
    words_run += used;
    run_header = ~0u;
    used = 0;
    bool second = buffer == memory;
    buffer = memory + (second ? BUFFER_WORDS : 0);
    buffer_physical = memory_physical + (second ? BUFFER_BYTES : 0);
    return true;
}

// Waits for the started run, if any.
static bool finish(void)
{
    if (!pending) return true;
    pending = false;
    bool done = wait_idle() && REG(CACHE1_DMA_GET) == title_put;
    check_errors();
    masked = false;
    REG(PGRAPH_INTR_EN) = saved_intr_en;
    if (!done) {
        note("our commands did not finish (get %x put %x cache1 %x pgraph %x): skipping them", REG(CACHE1_DMA_GET), REG(CACHE1_DMA_PUT), REG(CACHE1_STATUS), REG(PGRAPH_STATUS));
        REG(CACHE1_DMA_PUSH) &= ~1u;
        REG(CACHE1_DMA_GET) = title_put;
        REG(CACHE1_DMA_PUSH) |= 1u;
        failed = true;
    }
    return done;
}

static bool EndFrame(void)
{
    if (!in_frame) return false;
    if (in_begin) method1(NV097_SET_BEGIN_END, 0);
    in_frame = in_begin = false;
    if (overflow) note("a command did not fit in the buffer: dropped");

    if (draw_ready) {
        // The transform context back (methods: RDI writes are not for this).
        tail(16 << 18 | SUBCHANNEL << 13 | NV097_SET_COMPOSITE_MATRIX);
        for (int i = 0; i < 16; i++) tail(saved_composite[i]);
        tail(4 << 18 | SUBCHANNEL << 13 | NV097_SET_VIEWPORT_OFFSET);
        for (int i = 0; i < 4; i++) tail(saved_viewport_offset[i]);
        tail(1 << 18 | SUBCHANNEL << 13 | NV097_SET_DIFFUSE_COLOR4UB);
        tail(0xFFFFFFFF);
        tail(16 << 18 | SUBCHANNEL << 13 | NV097_SET_TEXTURE_MATRIX);
        for (int i = 0; i < 16; i++) tail(saved_texture_matrix[i]);
        tail(2 << 18 | SUBCHANNEL << 13 | NV097_SET_TEXCOORD0_2F);
        tail(0);
        tail(0);
        // The title's own texture offset, as a method: xemu re-reads stage 0
        // (restored below) only after a texture method.
        tail(1 << 18 | SUBCHANNEL << 13 | NV097_SET_TEXTURE_OFFSET);
        tail(saved_value(0x1A24));
    }
    if (ctx_mode == CTX_OFF && title_target_found)
        for (u32 i = 0; i < TARGET_COMMANDS; i++) {
            tail(target_commands[i]);
            for (u32 k = 0; k < target_commands[i] >> 18; k++) tail(title_target[i][k]);
        }
    if (wide) {
        if (ctx_mode == CTX_OFF)  // xemu: our arrays stay set until the title sets its own, and may lie above its limit
            for (u32 slot = 0; slot <= 3; slot += 3) tail(1 << 18 | SUBCHANNEL << 13 | (NV097_SET_VERTEX_DATA_ARRAY_OFFSET + 4 * slot)), tail(0);
        // Its target too, if the title's was not found: then the spare object stays under it, raised.
        stay_wide = ctx_mode == CTX_OFF && !title_target_found;
        bind_objects(tail, HANDLE_ALL, stay_wide ? HANDLE_SPARE : HANDLE_COLOR, HANDLE_ZETA);
    }
    if (!failed) run();
    finish();
    restore_registers();
    if (wide && !stay_wide) widen_end();
    ctx_restore();
    refused = frame_errors != 0;
    if (frame_errors && bad_frames++ < 12) note_state("frame refused");  // it shows whatever its memory held
    if (frames++ < 3 || failed) note("frame %u: %u words, %u ms", frames, words_run, now_ms() - frame_start);
    return !failed && !frame_errors;
}

static void Release(void)
{
    first_frame = true;
    refused = false;
    if (in_frame || !memory) return;
    finish();
    MmFreeContiguousMemory((PVOID)memory);
    memory = buffer = NULL;
}

// --- clearing ----------------------------------------------------------------------

static u32 channel(float value, u32 max)
{
    if (!(value > 0)) return 0;  // also NaN
    if (value >= 1) return max;
    return (u32)(value * max + 0.5f);
}

static void ClearColor(float red, float green, float blue, float alpha)
{
    if (color_format == 0x3)
        clear_value = channel(red, 31) << 11 | channel(green, 63) << 5 | channel(blue, 31);
    else if (color_format == 0x1)
        clear_value = channel(red, 31) << 10 | channel(green, 31) << 5 | channel(blue, 31);
    else
        clear_value = channel(alpha, 255) << 24 | channel(red, 255) << 16 | channel(green, 255) << 8 | channel(blue, 255);
}

static void Clear(unsigned long mask)
{
    if (!in_frame || in_begin || !(mask & GPU_COLOR_BUFFER_BIT)) return;
    int x0 = scissor_x < 0 ? 0 : scissor_x, y0 = scissor_y < 0 ? 0 : scissor_y;
    int x1 = scissor_x + scissor_w, y1 = scissor_y + scissor_h;  // exclusive
    if (x1 > (int)target.width) x1 = target.width;
    if (y1 > (int)target.height) y1 = target.height;
    if (x1 <= x0 || y1 <= y0) return;
    method1(NV097_SET_COLOR_CLEAR_VALUE, clear_value);
    method(NV097_SET_CLEAR_RECT_HORIZONTAL, 2);
    word((u32)(x1 - 1) << 16 | (u32)x0);  // inclusive
    word((u32)(y1 - 1) << 16 | (u32)y0);
    method1(NV097_CLEAR_SURFACE, CLEAR_COLOR_ARGB);
}

// --- drawing -------------------------------------------------------------------------

// The fixed state of our drawing, sent before the first Begin of a frame.
static void draw_setup(void)
{
    // Fixed function, privileged constant range (as the dash runs: CSV0_D
    // 0x80040000). xemu ignores the range; the hardware probably reads the
    // fixed-function matrices from it.
    method1(NV097_SET_TRANSFORM_EXECUTION_MODE, 1 << 2);
    // As D3D has it without D3DRS_YUVENABLE. A title has that on for a video, and with it
    // the GPU refuses to draw with any other texture (nsource 800: Halo 2's first video).
    method1(NV097_SET_CONTROL0, 0x100001);
    method1(NV097_SET_SKIN_MODE, 0);
    method1(NV097_SET_LIGHTING_ENABLE, 0);
    method1(NV097_SET_LIGHT_TWO_SIDE_ENABLE, 0);
    method1(NV097_SET_SPECULAR_ENABLE, 0);
    method1(NV097_SET_FOG_ENABLE, 0);
    method1(NV097_SET_ALPHA_TEST_ENABLE, 0);
    method1(NV097_SET_CULL_FACE_ENABLE, 0);
    method1(NV097_SET_DEPTH_TEST_ENABLE, 0);
    method1(NV097_SET_DEPTH_MASK, 0);
    method1(NV097_SET_STENCIL_TEST_ENABLE, 0);
    method1(NV097_SET_COLOR_MASK, 0x01010101);
    // Raster modes the title may have left on (the dash switches edge
    // antialiasing on for some draws: every shared edge then showed as a
    // seam, and sub-pixel wires as lines). The context switch puts them back.
    method(NV097_SET_POINT_SMOOTH_ENABLE, 3);
    word(0), word(0), word(0);
    method(NV097_SET_POLY_OFFSET_POINT_ENABLE, 3);
    word(0), word(0), word(0);
    method1(NV097_SET_STIPPLE_CONTROL, 0);
    method1(NV097_SET_LOGIC_OP_ENABLE, 0);
    method1(NV097_SET_ANTI_ALIASING_CONTROL, 0xFFFF0000);  // multisampling off, all samples
    method1(NV097_SET_SHADE_MODE, 0x1D01);  // smooth
    method(NV097_SET_FRONT_POLYGON_MODE, 2);
    word(0x1B02);  // fill
    word(0x1B02);
    method(NV097_SET_CLIP_MIN, 2);
    word(bits(0.0f));
    word(bits(16777215.0f));

    // Vertices reach the GPU in quarter pixels (Vertex2s is 16-bit), so the
    // composite matrix scales x and y by 1/4; no offset.
    method(NV097_SET_COMPOSITE_MATRIX, 16);
    for (int i = 0; i < 16; i++) word(bits(i % 5 ? 0.0f : i < 10 ? 0.25f : 1.0f));
    method(NV097_SET_VIEWPORT_OFFSET, 4);
    for (int i = 0; i < 4; i++) word(0);

    // Stage 0 texture coordinates as given: no texgen, identity matrix (the
    // matrix may be switched on by the title; identity makes that harmless).
    for (int i = 0; i < 4; i++) method1(NV097_SET_TEXGEN_S + i * 4, 0);
    method(NV097_SET_TEXTURE_MATRIX, 16);
    for (int i = 0; i < 16; i++) word(bits(i % 5 == 0 ? 1.0f : 0.0f));

    // One combiner stage: r0 = colour * (texture or 1); out = r0.
    method1(NV097_SET_COMBINER_CONTROL, 1);
    method1(NV097_SET_COMBINER_COLOR_OCW, RC_R0 << 4);
    method1(NV097_SET_COMBINER_ALPHA_OCW, RC_R0 << 4);
    method(NV097_SET_COMBINER_SPECULAR_FOG_CW0, 2);
    word(RC_R0);                    // final: A*B + (1-A)*C + D with D = r0
    word((RC_R0 | RC_ALPHA) << 8);  // G (alpha) = r0.a
    draw_ready = true;
}

// Texture formats (api.h) on the NV2A: colour code, bytes per pixel (0: DXT
// blocks), linear (any size, texel coordinates) or not (powers of two).
static u32 nv_color(u32 format)
{
    return format == GPU_RGBA8 ? 0x12 : format == GPU_RGB565 ? 0x11 : format == GPU_RGBA8_SWIZZLED ? 0x06
         : format == GPU_DXT1 ? 0x0C : format == GPU_DXT3 ? 0x0E : format == GPU_DXT5 ? 0x0F : 0;
}
static u32 pixel_bytes(u32 format) { return format == GPU_RGBA8 || format == GPU_RGBA8_SWIZZLED ? 4 : format == GPU_RGB565 ? 2 : 0; }
static bool is_linear(u32 format) { return format == GPU_RGBA8 || format == GPU_RGB565; }

static void send_texture(void)
{
    const GPU_TEXTURE *t = texturing ? bound : NULL;
    u32 b = t ? RC_T0 : RC_ZERO | RC_INVERT;
    method1(NV097_SET_COMBINER_COLOR_ICW, RC_V0 << 24 | b << 16);
    method1(NV097_SET_COMBINER_ALPHA_ICW, (RC_V0 | RC_ALPHA) << 24 | (b | RC_ALPHA) << 16);
    method1(NV097_SET_SHADER_STAGE_PROGRAM, t ? 1 : 0);  // stage 0: 2D texture
    if (t) {
        bool linear = is_linear(t->format);
        u32 log_w = 0, log_h = 0;
        while ((1u << log_w) < t->width) log_w++;
        while ((1u << log_h) < t->height) log_h++;
        u32 color = nv_color(t->format);
        method(NV097_SET_TEXTURE_OFFSET, 6);
        word(t->address);
        // DMA A, border from the border colour (as nxdk; the texture has none), 2D, 1 level
        word(1 | 1 << 3 | 2 << 4 | color << 8 | 1 << 16 | (linear ? 0 : log_w << 20 | log_h << 24));
        word(0x00030303);              // clamp to edge in u, v, p
        word(0x40000000 | 0xFFF << 6);  // on, LOD 0 only
        // Pitch: only linear textures use it, but the hardware refuses 0.
        u32 pitch = t->pitch ? t->pitch : t->width * (pixel_bytes(t->format) ? pixel_bytes(t->format) : 4);
        word(pitch << 16);
        word(0x02024000);  // linear min and mag, Gaussian kernel (0 is not one: as nxdk), no LOD bias
        if (linear) method1(NV097_SET_TEXTURE_IMAGE_RECT, t->width << 16 | t->height);
    } else {
        method1(NV097_SET_TEXTURE_CONTROL0, 0);
    }
    texture_sent = true;
}

static void Enable(unsigned long capability)
{
    if (capability == GPU_BLEND && !blend) blend = true, blend_sent = false;
    if (capability == GPU_TEXTURE_2D && !texturing) texturing = true, texture_sent = false;
}

static void Disable(unsigned long capability)
{
    if (capability == GPU_BLEND && blend) blend = false, blend_sent = false;
    if (capability == GPU_TEXTURE_2D && texturing) texturing = false, texture_sent = false;
}

static void BlendFunc(unsigned long source, unsigned long destination)
{
    blend_source = source, blend_destination = destination;
    blend_sent = false;
}

static void BindTexture(const GPU_TEXTURE *texture)
{
    if (texture != bound) bound = texture, texture_sent = false;
}

// The state a draw needs, sent when it changed.
static void draw_state(void)
{
    if (!draw_ready) draw_setup();
    if (!blend_sent) {
        method1(NV097_SET_BLEND_ENABLE, blend);
        method(NV097_SET_BLEND_FUNC_SFACTOR, 2);
        word(blend_source);  // the GL values are the NV2A's
        word(blend_destination);
        method1(NV097_SET_BLEND_EQUATION, GL_FUNC_ADD);
        blend_sent = true;
    }
    if (!texture_sent) send_texture();
}

static void Begin(unsigned long mode)
{
    if (!in_frame || in_begin || mode < GPU_POINTS || mode > GPU_QUADS) return;
    draw_state();
    method1(NV097_SET_BEGIN_END, mode + 1);  // GL_POINTS 0 .. GL_QUADS 7 -> 1 .. 8
    in_begin = true;
}

static void End(void)
{
    if (!in_begin) return;
    method1(NV097_SET_BEGIN_END, 0);
    in_begin = false;
}

static void Color4ub(u8 red, u8 green, u8 blue, u8 alpha)
{
    if (in_frame) method1(NV097_SET_DIFFUSE_COLOR4UB, (u32)alpha << 24 | (u32)blue << 16 | (u32)green << 8 | red);
}

static void Vertex3f(float x, float y, float z)
{
    if (!in_begin) return;
    method(NV097_SET_VERTEX3F, 3);  // w = 1; the third word ends the vertex
    word(bits(x * 4));              // quarter pixels, as Vertex2s
    word(bits(y * 4));
    word(bits(z));
}

/* Vertices as packed shorts in one non-increasing run: one word each (the
 * header's count is raised while calls follow each other). xemu: each
 * SET_VERTEX_DATA2S on attribute 0 ends a vertex, z 0, w 1. */

static void Vertex2s(short x, short y)
{
    if (!in_begin) return;
    // The header is only written, never read back (write-combined memory).
    u32 header = 0x40000000 | SUBCHANNEL << 13 | NV097_SET_VERTEX_DATA2S;  // non-increasing: the same method for every word
    if (run_header < used && run_count < 0x7FF && used < BUFFER_WORDS - RESERVE_WORDS) {
        buffer[run_header] = header | ++run_count << 18;
    } else {
        method(NV097_SET_VERTEX_DATA2S, 1);
        if (overflow) return;
        run_count = 1;
        buffer[used - 1] = header | 1 << 18;
        run_header = used - 1;
    }
    buffer[used++] = (u32)(u16)x | (u32)(u16)y << 16;
}

static void Vertices2s(const unsigned long *xy, unsigned long count)
{
    if (!in_begin) return;
    u32 header = 0x40000000 | SUBCHANNEL << 13 | NV097_SET_VERTEX_DATA2S;
    while (count) {
        if (!(run_header < used && run_count < 0x7FF && used < BUFFER_WORDS - RESERVE_WORDS)) {
            method(NV097_SET_VERTEX_DATA2S, 1);  // room for at least one word
            if (overflow) return;
            run_count = 0;
            run_header = used - 1;
        }
        u32 room = 0x7FF - run_count, left = BUFFER_WORDS - RESERVE_WORDS - used;
        if (room > left) room = left;
        if (room > count) room = count;
        for (u32 i = 0; i < room; i++) buffer[used + i] = xy[i];
        used += room, run_count += room, xy += room, count -= room;
        buffer[run_header] = header | run_count << 18;
    }
}

static void Flush(void)
{
    if (in_frame && !failed && used) run();
}

// --- memory -----------------------------------------------------------------------

/* The GPU reads and draws through the title's DMA objects, each with a limit.
 * D3D makes those over all of memory with the same one: 0x7FFAFFF in most titles
 * on a 128 MB console, 0x3FFAFFF in Halo's (D3D8 1.0.3925), where anything above
 * 64 MB is a GPU error. The smallest of them counts, found in the object table. */
#define PFIFO_RAMHT 0x2210
#define WIDE_LIMIT 0x7FFAFFFu  // as later D3Ds set it on 128 MB

// The object of one of D3D's small handles (they lie at the index of the same
// number), as an offset in the GPU's registers; 0 if it is not one over memory.
static u32 memory_object(u32 handle)
{
    u32 entry = RAMIN + ((REG(PFIFO_RAMHT) >> 4 & 0x1F) << 12) + handle * 8, context = REG(entry + 4);
    if (REG(entry) != handle || !(context & 0x80000000u)) return 0;
    u32 object = RAMIN + ((context & 0xFFFF) << 4);
    return (REG(object) & 0xFFF) == 0x03D ? object : 0;
}

/* The way around the 64 MB limit of the first D3Ds. HANDLE_SPARE is an object over
 * the same memory as the ones the title draws through, and bound to nothing: for
 * our frame its limit is raised and our commands bind it, then they bind the
 * title's own again. Those are never changed. Only with all four exactly alike. */
static u32 spare_object(u32 limit)
{
    static const u8 bound_ones[] = { HANDLE_ALL, HANDLE_COLOR, HANDLE_ZETA };
    u32 spare = memory_object(HANDLE_SPARE);
    if (!spare || (REG(spare + 4) != limit && !stay_wide)) return 0;
    for (u32 i = 0; i < sizeof bound_ones; i++) {
        u32 object = memory_object(bound_ones[i]);
        if (!object || object == spare) return 0;
        for (u32 at = 0; at < 16; at += 4)
            if (REG(object + at) != (at == 4 ? limit : REG(spare + at))) return 0;
    }
    return spare;
}

static u32 narrow;  // the title's limit, when frames have to raise it; 0: they do not
static u32 widened;

static bool can_widen(void) { return !narrow || spare_object(narrow); }

static bool widen(void)
{
    if (!narrow || !(widened = spare_object(narrow))) return false;
    REG(widened + 4) = WIDE_LIMIT;
    (void)REG(widened + 4);
    return true;
}

static void widen_end(void)
{
    REG(widened + 4) = narrow;
    (void)REG(widened + 4);
}

static bool high_memory_there(void)
{
    MM_STATISTICS memory_now = { .Length = sizeof memory_now };
    return NT_SUCCESS(MmQueryStatistics(&memory_now)) && memory_now.TotalPhysicalPages > 0x4000;
}

static bool reaches_high_memory(void)
{
    static u32 reach;
    if (!reach) {
        u32 table = REG(PFIFO_RAMHT), bytes = 0x1000u << (table >> 16 & 3), found = 0;
        u32 entries = RAMIN + ((table >> 4 & 0x1F) << 12);
        reach = ~0u;
        for (u32 at = 0; at < bytes; at += 8) {
            u32 context = REG(entries + at + 4);
            if (!(context & 0x80000000u)) continue;
            u32 object = RAMIN + ((context & 0xFFFF) << 4), class = REG(object) & 0xFFF, limit = REG(object + 4);
            if ((class != 0x002 && class != 0x003 && class != 0x03D) || limit < 0x3000000) continue;  // small ones: notifiers
            found++;
            if (limit < reach) reach = limit;
        }
        if (!found) reach = 1;
        note("the title's GPU objects reach %x (%u of them)", reach, found);
        if (reach < 0x7FF0000 && high_memory_there()) {
            if (spare_object(reach)) narrow = reach;
            note(narrow ? "frames raise the spare one (%x) to reach above 64 MB" : "no spare one like the others: nothing above 64 MB",
                 narrow ? spare_object(narrow) - RAMIN : 0);
        }
    }
    return reach >= 0x7FF0000 || narrow;
}

// --- vertex arrays ---------------------------------------------------------------
// Slot 0 is the position, 3 the diffuse colour (D3D's and xemu's numbering).
// Every other slot is switched off while we draw (the title's may point
// anywhere); the context switch puts the title's back at the end of a frame.

static u32 vertex_stride, vertex_address, color_stride, color_address;

static void *AllocMemory(unsigned long bytes, unsigned long *address)
{
    void *memory = reaches_high_memory() ? high_memory(bytes, PAGE_READWRITE | PAGE_WRITECOMBINE) : NULL;
    if (!memory) memory = MmAllocateContiguousMemoryEx(bytes, 0, 0x7FFFFFF, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
    static bool told;
    if (memory && !told) {
        told = true;
        note("first memory block at %x", (u32)MmGetPhysicalAddress(memory));  // above 0x4000000: high_memory
    }
    if (memory && address) *address = (u32)MmGetPhysicalAddress(memory);
    return memory;
}

static void FreeMemory(void *memory)
{
    if (memory) MmFreeContiguousMemory(memory);
}

static void VertexPointer(unsigned long stride, unsigned long address)
{
    vertex_stride = stride, vertex_address = address, arrays_sent = false;
}

static void ColorPointer(unsigned long stride, unsigned long address)
{
    color_stride = stride, color_address = address, arrays_sent = false;
}

static void send_arrays(void)
{
    method(NV097_SET_VERTEX_DATA_ARRAY_FORMAT, 16);
    for (u32 slot = 0; slot < 16; slot++)
        word(slot == 0 ? ARRAY_TYPE_S32K | 2 << 4 | vertex_stride << 8
             : slot == 3 && color_address ? ARRAY_TYPE_UB_D3D | 4 << 4 | color_stride << 8
             : ARRAY_TYPE_F);  // size 0: off
    method(NV097_SET_VERTEX_DATA_ARRAY_OFFSET, 16);
    for (u32 slot = 0; slot < 16; slot++) word(slot == 0 ? vertex_address : slot == 3 ? color_address : 0);
    method1(NV097_INVALIDATE_VERTEX_CACHE_FILE, 0);  // the CPU wrote the vertices since
    arrays_sent = true;
}

static void DrawElements(unsigned long mode, unsigned long count, const unsigned short *indices)
{
    if (!in_frame || in_begin || !count || !vertex_address || mode < GPU_POINTS || mode > GPU_QUADS) return;
    draw_state();
    if (!arrays_sent) send_arrays();
    method1(NV097_SET_BEGIN_END, mode + 1);
    // Two indices a word, in non-increasing runs (one method, many words).
    const u32 *pairs = (const u32 *)indices;
    for (u32 words = count / 2; words && !overflow;) {
        u32 n = words < 0x7FF ? words : 0x7FF, left = BUFFER_WORDS - RESERVE_WORDS - used;
        if (left > 64 && n > left - 1) n = left - 1;  // fill this buffer; a fuller run goes to the next
        method(NV097_ARRAY_ELEMENT16, n);
        if (overflow) break;
        buffer[used - 1] |= 0x40000000;
        for (u32 i = 0; i < n; i++) buffer[used + i] = pairs[i];
        used += n, pairs += n, words -= n;
    }
    if (count & 1) method1(NV097_ARRAY_ELEMENT32, indices[count - 1]);
    method1(NV097_SET_BEGIN_END, 0);
}

// --- textures --------------------------------------------------------------------------

static bool TexImage2D(GPU_TEXTURE *texture, unsigned long format, unsigned long width, unsigned long height,
                       const void *pixels)
{
    *texture = (GPU_TEXTURE){ 0 };
    if (!width || !height || width > 4096 || height > 4096) return false;
    u32 bytes, pitch, row, rows;
    if (!nv_color(format)) return false;
    if (is_linear(format)) {
        row = width * pixel_bytes(format);
        pitch = (row + 63) & ~63u;  // linear rows start 64-byte aligned
        rows = height;
    } else {
        if (width & (width - 1) || height & (height - 1)) return false;  // powers of two
        u32 blocks = ((width + 3) / 4) * ((height + 3) / 4);
        row = pixel_bytes(format) ? width * height * pixel_bytes(format) : blocks * (format == GPU_DXT1 ? 8 : 16);
        pitch = 0, rows = 1;  // one block of data, as stored
    }
    bytes = pitch ? pitch * rows : row;
    void *memory = reaches_high_memory() ? high_memory(bytes, PAGE_READWRITE | PAGE_WRITECOMBINE) : NULL;
    if (!memory) memory = MmAllocateContiguousMemoryEx(bytes, 0x400000, 0x7FFFFFF, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!memory) memory = MmAllocateContiguousMemoryEx(bytes, 0, 0x7FFFFFF, 0, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (!memory) return false;
    if (pixels) {
        const u8 *from = pixels;
        u8 *to = memory;
        for (u32 y = 0; y < rows; y++, from += row, to += pitch ? pitch : row)
            for (u32 i = 0; i < row; i++) to[i] = from[i];
    }
    __asm__ volatile("sfence" ::: "memory");  // write-combined: out to memory before the GPU reads
    texture->pixels = memory;
    texture->address = (u32)MmGetPhysicalAddress(memory);
    texture->width = width, texture->height = height, texture->pitch = pitch, texture->format = format;
    return true;
}

static void DeleteTexture(GPU_TEXTURE *texture)
{
    if (bound == texture) bound = NULL, texture_sent = false;
    if (texture->pixels) MmFreeContiguousMemory(texture->pixels);
    *texture = (GPU_TEXTURE){ 0 };
}

static void TexCoord2f(float s, float t)
{
    if (!in_frame) return;
    bool linear = bound && is_linear(bound->format);
    method(NV097_SET_TEXCOORD0_2F, 2);
    word(bits(linear ? s * bound->width : s));
    word(bits(linear ? t * bound->height : t));
}

static void Transform(float scale, float dx, float dy)
{
    if (!in_frame || in_begin) return;
    method(NV097_SET_COMPOSITE_MATRIX, 16);  // as BeginFrame's, x and y scaled
    for (int i = 0; i < 16; i++) word(bits(i % 5 ? 0.0f : i < 10 ? 0.25f * scale : 1.0f));
    method(NV097_SET_VIEWPORT_OFFSET, 4);
    word(bits(dx));
    word(bits(dy));
    word(0);
    word(0);
}

// --- \Device\Gpu (api.h) ------------------------------------------------------------

static const GPU table = {
    GPU_VERSION, BeginFrame, EndFrame, ClearColor, Scissor, Clear,
    Enable, Disable, BlendFunc, Begin, End, Color4ub, Vertex3f,
    TexImage2D, DeleteTexture, BindTexture, TexCoord2f, Vertex2s, Vertices2s, Flush,
    AllocMemory, FreeMemory, VertexPointer, ColorPointer, DrawElements, Transform, Release, Ready,
};
static DRIVER_OBJECT driver;
#define FILE_DEVICE_UNKNOWN_ 0x22
#define DO_DEVICE_INITIALIZING_ 0x10

static NTSTATUS NTAPI dispatch(PDEVICE_OBJECT device, PIRP irp)
{
    (void)device;
    *(volatile NTSTATUS *)((u8 *)irp + 0x10) = (NTSTATUS)0xC0000010L;  // IoStatus, as netcore does
    *(volatile ULONG *)((u8 *)irp + 0x14) = 0;
    IofCompleteRequest(irp, 0);
    return (NTSTATUS)0xC0000010L;
}

static bool publish(void)
{
    for (int i = 0; i < 0xE; i++) driver.MajorFunction[i] = dispatch;
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, GPU_DEVICE);
    if (!NT_SUCCESS(IoCreateDevice(&driver, sizeof(const GPU *), &name, FILE_DEVICE_UNKNOWN_, FALSE, &device)))
        return false;
    *(const GPU **)device->DeviceExtension = &table;
    device->Flags &= ~DO_DEVICE_INITIALIZING_;
    return true;
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);
    if (!publish()) {
        note("IoCreateDevice failed");
        return STATUS_UNSUCCESSFUL;
    }
    note("at %x", (u32)info->base);
    return STATUS_SUCCESS;
}
