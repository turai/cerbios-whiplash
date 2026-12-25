// PC check of the cache renderer: same code as the plugin, stdio for files.
//   cc -std=c23 -O2 -I.. cachetest.c ../render.c ../xip.c ../scene.c ../raster.c ../cache.c -o cachetest
//   ./cachetest settings3.xip mainmenu5.xip WIDTH HEIGHT out.ovc out.pam
// out.pam is the cache decoded over a dark backdrop (view or convert with any
// image tool).
#include <stdio.h>
#include <stdlib.h>
#include "render.h"

void *render_alloc(u32 bytes) { return malloc(bytes); }
void render_free(void *block) { free(block); }
bool render_read(void *file, u32 offset, void *buffer, u32 length)
{
    return fseek(file, offset, SEEK_SET) == 0 && fread(buffer, 1, length, file) == length;
}
bool render_write(void *file, const void *buffer, u32 length) { return fwrite(buffer, 1, length, file) == length; }

int main(int argc, char **argv)
{
    if (argc != 7) return fprintf(stderr, "usage: cachetest settings3.xip mainmenu5.xip W H out.ovc out.pam\n"), 2;
    FILE *a = fopen(argv[1], "rb"), *b = fopen(argv[2], "rb"), *o = fopen(argv[5], "wb");
    u32 w = atoi(argv[3]), h = atoi(argv[4]);
    if (!a || !b || !o) return perror("open"), 1;
    if (!cache_build(a, b, o, w, h)) return fprintf(stderr, "cache_build failed\n"), 1;
    fclose(o);

    // decode
    FILE *in = fopen(argv[5], "rb");
    u32 head[3];
    if (fread(head, 4, 3, in) != 3 || head[0] != 0x3143564F) return fprintf(stderr, "bad cache\n"), 1;
    u8 *img = malloc(w * h * 3);
    for (u32 i = 0; i < w * h; i++) img[i * 3] = 2, img[i * 3 + 1] = 10, img[i * 3 + 2] = 2;
    long pixels = 0;
    for (u32 y = 0; y < h; y++) {
        u16 runs;
        if (fread(&runs, 2, 1, in) != 1) return fprintf(stderr, "short at row %u\n", y), 1;
        for (u32 r = 0; r < runs; r++) {
            u16 xr[2];
            fread(xr, 2, 2, in);
            for (u32 x = xr[0]; x < (u32)xr[0] + xr[1]; x++) {
                u32 p;
                fread(&p, 4, 1, in);
                u32 a8 = p >> 24;
                u8 *d = img + (y * w + x) * 3;
                d[0] = (u8)((p >> 16 & 255) + d[0] * (255 - a8) / 255);
                d[1] = (u8)((p >> 8 & 255) + d[1] * (255 - a8) / 255);
                d[2] = (u8)((p & 255) + d[2] * (255 - a8) / 255);
                pixels++;
            }
        }
    }
    long size = ftell(in);
    fclose(in);
    FILE *pam = fopen(argv[6], "wb");
    fprintf(pam, "P6\n%u %u\n255\n", w, h);
    fwrite(img, 1, w * h * 3, pam);
    fclose(pam);
    printf("cache %ld bytes, %ld drawn pixels of %u\n", size, pixels, w * h);
    return 0;
}
