#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int16_t i16;

typedef struct {
    u8 *data;
    size_t size, capacity;
} Bytes;

Bytes bytes_new(size_t size);
Bytes bytes_copy(const u8 *data, size_t size);
void bytes_free(Bytes *b);
void bytes_resize(Bytes *b, size_t size);
void bytes_append(Bytes *b, const void *data, size_t size);
void bytes_push(Bytes *b, u8 value);
bool bytes_equal(Bytes a, Bytes b);

bool file_read(const char *path, Bytes *out);
bool file_write(const char *path, const void *data, size_t size);
bool make_dir(const char *path);
char *path_join(const char *dir, const char *name);

static inline u16 read16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static inline u32 read32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static inline void write16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static inline void write32(u8 *p, u32 v) { write16(p, (u16)v); write16(p + 2, (u16)(v >> 16)); }

static inline size_t min_size(size_t a, size_t b) { return a < b ? a : b; }

bool fail(const char *format, ...);
