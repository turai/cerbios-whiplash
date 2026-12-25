#include "bytes.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define mkdir(path, mode) _mkdir(path)
#endif

Bytes bytes_new(size_t size)
{
    Bytes b = { calloc(size ? size : 1, 1), size, size };
    return b;
}

Bytes bytes_copy(const u8 *data, size_t size)
{
    Bytes b = bytes_new(size);
    memcpy(b.data, data, size);
    return b;
}

void bytes_free(Bytes *b)
{
    free(b->data);
    *b = (Bytes){ 0 };
}

static void reserve(Bytes *b, size_t capacity)
{
    if (capacity <= b->capacity) return;
    size_t grown = b->capacity * 2 > capacity ? b->capacity * 2 : capacity;
    b->data = realloc(b->data, grown);
    b->capacity = grown;
}

void bytes_resize(Bytes *b, size_t size)
{
    reserve(b, size);
    if (size > b->size) memset(b->data + b->size, 0, size - b->size);
    b->size = size;
}

void bytes_append(Bytes *b, const void *data, size_t size)
{
    reserve(b, b->size + size);
    memcpy(b->data + b->size, data, size);
    b->size += size;
}

void bytes_push(Bytes *b, u8 value) { bytes_append(b, &value, 1); }

bool bytes_equal(Bytes a, Bytes b)
{
    return a.size == b.size && !memcmp(a.data, b.data, a.size);
}

bool file_read(const char *path, Bytes *out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    *out = bytes_new((size_t)size);
    bool ok = fread(out->data, 1, out->size, f) == out->size;
    fclose(f);
    if (!ok) bytes_free(out);
    return ok;
}

bool file_write(const char *path, const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    if (!f) return fail("write %s: %s", path, strerror(errno));
    bool ok = fwrite(data, 1, size, f) == size;
    ok &= fclose(f) == 0;
    return ok || fail("write %s: %s", path, strerror(errno));
}

bool make_dir(const char *path)
{
    char buffer[4096];
    snprintf(buffer, sizeof buffer, "%s", path);
    for (char *p = buffer + 1; *p; p++) {
        char separator = *p;
#ifdef _WIN32
        if (separator != '/' && separator != '\\') continue;
#else
        if (separator != '/') continue;
#endif
        *p = 0;
        mkdir(buffer, 0755);
        *p = separator;
    }
    return mkdir(buffer, 0755) == 0 || errno == EEXIST || fail("mkdir %s: %s", path, strerror(errno));
}

char *path_join(const char *dir, const char *name)
{
    static char buffers[4][4096];
    static int next;
    char *out = buffers[next++ & 3];
    snprintf(out, 4096, "%s/%s", dir, name);
    return out;
}

bool fail(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("error: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    return false;
}
