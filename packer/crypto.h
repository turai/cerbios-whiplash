#pragma once
#include "bytes.h"

typedef struct {
    u8 state[256];
    u8 i, j;
} Rc4;

void rc4_init(Rc4 *rc4, const u8 *key, size_t key_size);
void rc4_apply(Rc4 *rc4, u8 *data, size_t size);
void sha1(const u8 *data, size_t size, u8 digest[20]);
