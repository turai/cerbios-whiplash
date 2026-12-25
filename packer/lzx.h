#pragma once
#include "bytes.h"

extern const u8 lzx_extra_bits[51];
extern const u32 lzx_position_base[51];
int lzx_position_slots(void);

bool lzx_decompress(const u8 *data, size_t size, Bytes *out);
Bytes lzx_compress(const u8 *data, size_t size);
