/* A console for trying apps/xdi without one: a picture that scrolls, with a
 * 440 Hz tone (a click every second), through the plugin's own encoder.
 * Build and run (Linux): gcc -O2 -DXDI_TEST -o fake_console fake_console.c ../encode.c -lm
 *                        ./fake_console PICTURE.rgb WIDTH HEIGHT [LOSE], then: xdi 127.0.0.1
 * PICTURE as for encode_test; every LOSE-th packet is dropped. */
#include <arpa/inet.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../encode.h"

#define FPS 30
static int s;
static struct sockaddr_in viewer;
static u32 lose, sent_packets;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void send_packet(const void *packet, u32 bytes)
{
    if (lose && ++sent_packets % lose == 0) return;
    sendto(s, packet, bytes, 0, (struct sockaddr *)&viewer, sizeof viewer);
}

int main(int argc, char **argv)
{
    if (argc < 4) return 1;
    u32 w = (u32)atoi(argv[2]), h = (u32)atoi(argv[3]), frames = 0;
    lose = argc > 4 ? (u32)atoi(argv[4]) : 0;
    u8 *in = malloc(w * h * 3);
    u16 *picture = malloc(w * h * 2);
    FILE *f = fopen(argv[1], "rb");
    if (!f || fread(in, 3, w * h, f) != w * h) return 1;
    s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in own = { .sin_family = AF_INET, .sin_port = htons(XDI_PORT) };
    if (bind(s, (struct sockaddr *)&own, sizeof own)) return perror("bind"), 1;
    encode_init();
    Encoder e = { .sent = calloc(w / 4 * (h / 4), 8), .send = send_packet };
    int all = 1;
    double heard = -100, start = now();
    static struct { XdiSound header; short samples[XDI_PAIRS * 2]; } sound = { { XDI_SOUND, 0 } };
    for (double due = start;; due += 1.0 / FPS) {
        for (double left; (left = due - now()) > 0;) {
            struct pollfd p = { s, POLLIN, 0 };
            if (poll(&p, 1, (int)(left * 1000) + 1) <= 0) continue;
            u32 hello[2];
            struct sockaddr_in from;
            socklen_t n = sizeof from;
            if (recvfrom(s, hello, sizeof hello, 0, (struct sockaddr *)&from, &n) != 8 || hello[0] != XDI_HELLO) continue;
            if (now() - heard > XDI_VIEWER_MS / 1e3) all = 1, frames = 0, sound.header.position = 0, start = now();
            heard = now(), viewer = from;
            XdiStatus status = { XDI_STATUS, XDI_VERSION, XDI_STREAMING, 1, FPS, 640, 480, (u16)w, (u16)h, 1234, frames, 20000 };
            send_packet(&status, sizeof status);
        }
        if (now() - heard > XDI_VIEWER_MS / 1e3) continue;
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++) {
                const u8 *p = &in[(y * w + (y < h / 2 ? x + frames : x) % w) * 3];  // the upper half scrolls
                picture[y * w + x] = (u16)(p[0] >> 3 << 11 | p[1] >> 2 << 5 | p[2] >> 3);
            }
        encode_begin(&e, frames, (u32)(now() * 1000), w, h);
        for (u32 row = 0; row < h / 4; row++) encode_row(&e, picture + row * 4 * w, w * 2, row, all || row == frames % (h / 4));
        encode_end(&e);
        all = 0, frames++;
        while (sound.header.position < (now() - start) * 48000) {
            for (u32 i = 0; i < XDI_PAIRS; i++) {
                u32 at = sound.header.position + i;
                sound.samples[i * 2] = sound.samples[i * 2 + 1] = (short)(at % 48000 < 480 ? 20000 : 3000 * sin(at * 440 * 2 * 3.14159265 / 48000));
            }
            send_packet(&sound, sizeof sound);
            sound.header.position += XDI_PAIRS;
        }
    }
}
