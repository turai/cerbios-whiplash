#pragma once
/* XDI on the network: UDP, little-endian, the console on port XDI_PORT.
 * apps/xdi (src/protocol.rs) is the other end.
 *
 * The viewer sends XDI_HELLO once a second, by broadcast until a console
 * answers. The console streams to the address the first one came from, until
 * XDI_VIEWER_MS pass without another; other viewers are ignored meanwhile. */
#define XDI_PORT 28843
#define XDI_VERSION 1
#define XDI_PACKET 1304  // UDP data at most, as netiso's
#define XDI_VIEWER_MS 3500

#define XDI_MAGIC(a, b, c, d) ((unsigned)(a) | (unsigned)(b) << 8 | (unsigned)(c) << 16 | (unsigned)(d) << 24)
#define XDI_HELLO XDI_MAGIC('X', 'D', 'I', '?')   // viewer: then the version (4 bytes)
#define XDI_STATUS XDI_MAGIC('X', 'D', 'I', '!')  // console, after each hello: XdiStatus
#define XDI_VIDEO XDI_MAGIC('X', 'D', 'I', 'V')   // console: XdiVideo and runs of blocks
#define XDI_SOUND XDI_MAGIC('X', 'D', 'I', 'S')   // console: XdiSound and samples

// XdiStatus.state
enum {
    XDI_WAITING,   // the title has not presented a frame (or Cerbios' frame hook is off)
    XDI_STREAMING,
    XDI_NO_FRAMES, // the title's frame buffers were not found
    XDI_NO_MEMORY, // no room for the pictures
    XDI_NO_HOOK,   // not the Cerbios build this knows
};

typedef struct {
    unsigned magic;
    unsigned char version, state, gpu_scaled, fps;  // gpu_scaled: 0 = copied whole, the CPU shrinks it
    unsigned short source_width, source_height, width, height;
    unsigned encode_us;    // CPU time for the last frame's compression
    unsigned frames;       // sent to this viewer
    unsigned free_kb;      // the console's free memory
} XdiStatus;

/* A piece of a frame: blocks of 4x4 pixels, left to right and top to bottom,
 * from first on. After the header come runs: a byte with the kind in the top
 * two bits and the count - 1 in the rest, then the blocks' data. A block that
 * is not mentioned has not changed. Every packet can be used without the
 * others; a lost one leaves old blocks, which are all sent again in turn
 * within a few seconds. */
typedef struct {
    unsigned magic;
    unsigned frame;
    unsigned time_ms;               // the console's clock when the frame was taken
    unsigned short width, height;   // of the picture, multiples of 4
    unsigned short first;           // the first run's first block
    unsigned short last;            // 1: the frame's last packet
} XdiVideo;

enum {
    XDI_SKIP = 0 << 6,      // unchanged, no data
    XDI_FLAT = 1 << 6,      // one colour a block (R5G6B5, 2 bytes)
    XDI_BLOCKS = 2 << 6,    // DXT1, 8 bytes a block, always its four-colour mode
    XDI_SAME = 3 << 6,      // all of the run's blocks have one colour (2 bytes once)
};
#define XDI_RUN 64  // blocks at most

// What the title plays: 48 kHz, 16-bit stereo, as it goes to the DAC.
typedef struct {
    unsigned magic;
    unsigned position;  // of the first sample pair, counted since the viewer came
} XdiSound;
#define XDI_PAIRS 320  // in a packet
