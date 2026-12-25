/* Test of encode.c on a PC: every packet is taken apart again and compared.
 * Build and run: gcc -O2 -g -DXDI_TEST -o encode_test encode_test.c ../encode.c -lm && ./encode_test [PICTURE.rgb WIDTH HEIGHT [OUT.rgb]]
 * PICTURE: raw 24-bit RGB (magick in.png -resize 320x240! -depth 8 out.rgb). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../encode.h"

static int failures;
#define CHECK(x) do { if (!(x)) failures++, printf("line %d: %s\n", __LINE__, #x); } while (0)

#define MAX (856 / 4 * 480 / 4)
static u32 sent[MAX * 2], got[MAX * 2], packets, bytes, ends, lose;
static u8 kinds[4];

static void receive(const void *data, u32 n)
{
    const u8 *p = data, *end = p + n;
    const XdiVideo *h = data;
    CHECK(n >= sizeof *h && n <= XDI_PACKET);
    packets++, bytes += n, ends += h->last;
    if (lose && rand() % lose == 0) return;
    u32 at = h->first, all = h->width / 4u * (h->height / 4u);
    for (p += sizeof *h; p < end;) {
        u32 kind = *p & 0xC0, count = (*p++ & 0x3F) + 1;
        kinds[kind >> 6] = 1;
        CHECK(at + count <= all);
        if (at + count > all) return;
        for (u32 i = 0; i < count; i++, at++) {
            if (kind == XDI_SKIP) continue;
            CHECK(p + (kind == XDI_BLOCKS ? 8 : 2) <= end);
            if (kind == XDI_BLOCKS) memcpy(&got[at * 2], p, 8), p += 8;
            else got[at * 2] = (p[0] | p[1] << 8) * 0x10001u, got[at * 2 + 1] = 0;
            if (kind == XDI_FLAT) p += 2;
        }
        if (kind == XDI_SAME) p += 2;
    }
    CHECK(p == end);
}

static void rgb(u32 c, int out[3]) { out[0] = (c >> 11) * 255 / 31, out[1] = (c >> 5 & 63) * 255 / 63, out[2] = (c & 31) * 255 / 31; }
static void decode(const u32 block[2], int out[16][3])
{
    int c[4][3];
    rgb(block[0] & 0xFFFF, c[0]), rgb(block[0] >> 16, c[1]);
    for (int k = 0; k < 3; k++) c[2][k] = (2 * c[0][k] + c[1][k]) / 3, c[3][k] = (c[0][k] + 2 * c[1][k]) / 3;
    for (int i = 0; i < 16; i++) memcpy(out[i], c[block[1] >> (2 * i) & 3], sizeof c[0]);
}

static double error(const u16 *picture, u32 w, u32 h, u8 *rgb_out)
{
    double sum = 0;
    for (u32 y = 0; y < h; y++)
        for (u32 x = 0; x < w; x++) {
            int out[16][3], in[3];
            decode(&got[(y / 4 * (w / 4) + x / 4) * 2], out);
            rgb(picture[y * w + x], in);
            for (int k = 0; k < 3; k++) {
                int d = out[(y & 3) * 4 + (x & 3)][k] - in[k];
                sum += d * d;
                if (rgb_out) rgb_out[(y * w + x) * 3 + k] = (u8)out[(y & 3) * 4 + (x & 3)][k];
            }
        }
    return 10 * log10(255.0 * 255 * w * h * 3 / (sum + 1e-9));
}

static Encoder e = { .sent = sent, .send = receive };
static u32 frame;
static void encode(const u16 *picture, u32 w, u32 h, int all)
{
    packets = bytes = ends = 0;
    encode_begin(&e, frame++, 0, w, h);
    for (u32 row = 0; row < h / 4; row++) encode_row(&e, picture + row * 4 * w, w * 2, row, all);
    encode_end(&e);
    CHECK(ends == 1);
}
#define SAME_AS_SENT(w, h) CHECK(!memcmp(got, sent, (w) / 4 * (h) / 4 * 8))

int main(int argc, char **argv)
{
    encode_init();
    static u16 picture[856 * 480];
    u32 w = 320, h = 240;

    // One block at a time: the colours used are pixels of the block; two colours come back exactly.
    for (int n = 0; n < 200000; n++) {
        u16 block[16], a = (u16)rand(), b = (u16)rand();
        for (int i = 0; i < 16; i++) block[i] = rand() & 1 ? a : b;
        u32 out[2];
        int pixels[16][3], in[3];
        encode_block(block, 8, out);
        decode(out, pixels);
        u32 c0 = out[0] & 0xFFFF, c1 = out[0] >> 16;
        CHECK(c0 > c1 || (c0 == c1 && !out[1]));
        CHECK((c0 == a || c0 == b) && (c1 == a || c1 == b));
        int flat = !((a ^ b) & 0xF7DE);
        for (int i = 0; i < 16; i++) {
            rgb(block[i], in);
            for (int k = 0; k < 3; k++) CHECK(abs(in[k] - pixels[i][k]) <= (flat ? 9 : 0));
        }
        if (failures > 5) return 1;
    }
    __asm__ volatile("emms");

    // Flat areas, noise, single changes, in every mixture: the viewer ends up with what was sent.
    for (int n = 0; n < 3000; n++) {
        static const u32 sizes[4][2] = { { 320, 240 }, { 424, 240 }, { 640, 480 }, { 160, 120 } };
        w = sizes[n / 750][0], h = sizes[n / 750][1];
        int how = rand() % 6;
        if (n % 750 == 0) how = 0;
        if (how == 0) for (u32 i = 0; i < w * h; i++) picture[i] = (u16)rand();
        if (how == 1) memset(picture, rand(), sizeof picture);
        if (how == 2) for (u32 i = 0; i < w * h; i++) picture[i] = (u16)(i % w / 4 * 0x1234);  // flat, all different
        if (how == 3) for (int k = rand() % 400; k--;) picture[(u32)rand() % (w * h)] = (u16)rand();
        if (how == 4) for (u32 i = 0; i < w * h; i++) picture[i] = (u16)(i % w / 4 % (u32)(1 + n % 7) * 0x2345);
        encode(picture, w, h, n % 750 == 0);
        SAME_AS_SENT(w, h);
        encode(picture, w, h, 0);
        CHECK(packets == 1 && bytes == sizeof(XdiVideo));  // nothing changed
        encode(picture, w, h, 1);
        SAME_AS_SENT(w, h);
        if (failures) return printf("%d failed (case %d of round %d)\n", failures, how, n), 1;
    }
    CHECK(kinds[0] && kinds[1] && kinds[2] && kinds[3]);

    // Lost packets are repaired once all has been sent again.
    lose = 5;
    for (int n = 0; n < 20; n++) picture[n * 1000] ^= 0xFFFF, encode(picture, w, h, 0);
    lose = 0;
    encode(picture, w, h, 1);
    SAME_AS_SENT(w, h);

    if (argc > 3) {
        w = (u32)atoi(argv[2]), h = (u32)atoi(argv[3]);
        u8 *in = malloc(w * h * 3), *out = malloc(w * h * 3);
        FILE *f = fopen(argv[1], "rb");
        if (!f || fread(in, 3, w * h, f) != w * h) return printf("cannot read %s\n", argv[1]), 1;
        for (u32 i = 0; i < w * h; i++) picture[i] = (u16)(in[i * 3] >> 3 << 11 | in[i * 3 + 1] >> 2 << 5 | in[i * 3 + 2] >> 3);
        encode(picture, w, h, 1);
        double db = error(picture, w, h, out);
        clock_t start = clock();
        for (int i = 0; i < 1000; i++) encode(picture, w, h, 1);
        printf("%s: %u bytes in %u packets, %.1f dB against its R5G6B5 self, %.0f ns a block here\n", argv[1], bytes, packets, db,
               (double)(clock() - start) / CLOCKS_PER_SEC * 1e9 / 1000 / (w / 4 * h / 4));
        if (argc > 4) f = fopen(argv[4], "wb"), fwrite(out, 3, w * h, f), fclose(f);
    }
    printf(failures ? "%d failed\n" : "all good\n", failures);
    return failures != 0;
}
