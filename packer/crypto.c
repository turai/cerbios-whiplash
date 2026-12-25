#include "crypto.h"

static void swap(u8 *a, u8 *b)
{
    u8 t = *a;
    *a = *b;
    *b = t;
}

void rc4_init(Rc4 *rc4, const u8 *key, size_t key_size)
{
    for (int i = 0; i < 256; i++) rc4->state[i] = (u8)i;
    u8 j = 0;
    for (int i = 0; i < 256; i++) {
        j += rc4->state[i] + key[i % key_size];
        swap(&rc4->state[i], &rc4->state[j]);
    }
    rc4->i = rc4->j = 0;
}

void rc4_apply(Rc4 *rc4, u8 *data, size_t size)
{
    u8 *s = rc4->state;
    for (size_t n = 0; n < size; n++) {
        rc4->i++;
        rc4->j += s[rc4->i];
        swap(&s[rc4->i], &s[rc4->j]);
        data[n] ^= s[(u8)(s[rc4->i] + s[rc4->j])];
    }
}

static u32 rotl(u32 v, int n) { return v << n | v >> (32 - n); }

static void sha1_block(u32 h[5], const u8 *chunk)
{
    u32 w[80];
    for (int i = 0; i < 16; i++)
        w[i] = (u32)chunk[i * 4] << 24 | chunk[i * 4 + 1] << 16 | chunk[i * 4 + 2] << 8 | chunk[i * 4 + 3];
    for (int i = 16; i < 80; i++)
        w[i] = rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

    u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        u32 f, k;
        if (i < 20)      f = (b & c) | (~b & d),          k = 0x5A827999;
        else if (i < 40) f = b ^ c ^ d,                   k = 0x6ED9EBA1;
        else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
        else             f = b ^ c ^ d,                   k = 0xCA62C1D6;
        u32 t = rotl(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rotl(b, 30);
        b = a;
        a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
}

void sha1(const u8 *data, size_t size, u8 digest[20])
{
    u32 h[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    size_t whole = size & ~(size_t)63;
    for (size_t i = 0; i < whole; i += 64) sha1_block(h, data + i);

    u8 tail[128] = { 0 };
    size_t rest = size - whole;
    memcpy(tail, data + whole, rest);
    tail[rest] = 0x80;
    size_t tail_size = rest < 56 ? 64 : 128;
    u64 bits = (u64)size * 8;
    for (int i = 0; i < 8; i++) tail[tail_size - 1 - i] = (u8)(bits >> (i * 8));
    for (size_t i = 0; i < tail_size; i += 64) sha1_block(h, tail + i);

    for (int i = 0; i < 20; i++) digest[i] = (u8)(h[i / 4] >> (24 - i % 4 * 8));
}
