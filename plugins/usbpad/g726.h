#pragma once
// G.726 at 32 kbit/s, 4 bits a sample (g726.c): the wired 360 pad's headset sound.
typedef unsigned char u8;

typedef struct G726 {
    int yl;        // the quantizer's slow scale factor
    short yu, dms, dml, ap;
    short a[2], b[6], pk[2], dq[6], sr[2];
    char td;
} G726;

void g726_start(G726 *s);
u8 g726_encode(G726 *s, short sample);  // 0-15
short g726_decode(G726 *s, u8 code);
