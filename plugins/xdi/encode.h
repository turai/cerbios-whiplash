#pragma once
/* The picture compression (encode.c): no console code in it, so test/ runs it on a PC. */
#include "protocol.h"

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;

typedef struct {
    // Set by the caller:
    u32 *sent;       // width / 4 * height / 4 blocks of 8 bytes: what the viewer has
    void (*send)(const void *packet, u32 bytes);
    // The packet being filled:
    u32 used;        // bytes, 0: none begun
    u32 run_at;      // the last run's byte
    u32 next;        // the block after the last one in it
    u16 last_flat;   // the last run's last colour, if it is a flat one
    union {
        XdiVideo header;
        u8 bytes[XDI_PACKET];
    } packet;
} Encoder;

void encode_init(void);  // once, before the rest
void encode_begin(Encoder *e, u32 frame, u32 time_ms, u32 width, u32 height);
/* One row of blocks: 4 lines of R5G6B5 pixels, width of them, pitch bytes
 * apart. all: also the blocks the viewer should have already. */
void encode_row(Encoder *e, const u16 *pixels, u32 pitch, u32 row, int all);
void encode_end(Encoder *e);

// One block to DXT1: out[0] the two colours, out[1] the indices (0: one flat colour, twice).
void encode_block(const u16 *pixels, u32 pitch, u32 out[2]);
