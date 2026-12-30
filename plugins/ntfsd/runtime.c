// ntfsd: see ntfsd.h. What the compiler and ntfs-3g expect of a C library, and lwext4 (ext4d/ext4.lib).
#include <xboxkrnl/xboxkrnl.h>
#include <string.h>
#include "runtime.h"

typedef unsigned long long u64;
typedef unsigned int u32;

static int error;
int *__rxdk_errno(void) { return &error; }

static void *reserve;
static bool open;

bool reserve_memory(size_t bytes)
{
    if (!reserve) reserve = ExAllocatePool(bytes);
    return reserve;
}
void reserve_open(bool on) { open = on; }
void reserve_free(void)
{
    if (reserve) ExFreePool(reserve);
    reserve = NULL;
}

void *malloc(size_t bytes)
{
    void *memory = ExAllocatePool(bytes ? bytes : 1);
    if (!memory && open && reserve) {
        reserve_free();
        memory = ExAllocatePool(bytes ? bytes : 1);
    }
    if (!memory) error = 12;  // ENOMEM
    return memory;
}

void free(void *memory)
{
    if (memory) ExFreePool(memory);
}

void *calloc(size_t count, size_t size)
{
    void *memory = malloc(count * size);
    if (memory) memset(memory, 0, count * size);
    return memory;
}

void *realloc(void *old, size_t bytes)
{
    size_t had = old ? ExQueryPoolBlockSize(old) : 0;
    if (old && bytes <= had && bytes > had / 2) return old;
    void *memory = malloc(bytes);
    if (memory && old) memcpy(memory, old, had < bytes ? had : bytes);
    if (memory) free(old);
    return memory;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = a, *y = b;
    for (; n; x++, y++, n--)
        if (*x != *y) return *x - *y;
    return 0;
}

void *memmove(void *to, const void *from, size_t n)
{
    unsigned char *t = to;
    const unsigned char *f = from;
    if (t <= f || t >= f + n) return memcpy(to, from, n);
    while (n--) t[n] = f[n];
    return to;
}

size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

int strncmp(const char *a, const char *b, size_t n)
{
    for (; n; a++, b++, n--)
        if (*a != *b || !*a) return (unsigned char)*a - (unsigned char)*b;
    return 0;
}
int strcmp(const char *a, const char *b) { return strncmp(a, b, ~0u); }

char *strncpy(char *to, const char *from, size_t n)
{
    size_t i = 0;
    for (; i < n && from[i]; i++) to[i] = from[i];
    for (; i < n; i++) to[i] = 0;
    return to;
}

char *strcpy(char *to, const char *from) { return memcpy(to, from, strlen(from) + 1); }

char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return NULL;
    }
}

char *strrchr(const char *s, int c)
{
    const char *last = NULL;
    for (;; s++) {
        if (*s == (char)c) last = s;
        if (!*s) return (char *)last;
    }
}

char *strstr(const char *s, const char *part)
{
    size_t n = strlen(part);
    for (; *s; s++)
        if (!strncmp(s, part, n)) return (char *)s;
    return NULL;
}

char *strdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *copy = malloc(n);
    return copy ? memcpy(copy, s, n) : NULL;
}

// Shell's sort: short, and good enough for the names of one block of a folder.
void qsort(void *of, size_t count, size_t size, int (*compare)(const void *, const void *))
{
    unsigned char *all = of;
    for (size_t gap = count / 2; gap; gap /= 2)
        for (size_t i = gap; i < count; i++)
            for (size_t k = i; k >= gap && compare(all + (k - gap) * size, all + k * size) > 0; k -= gap)
                for (size_t b = 0; b < size; b++) {
                    unsigned char *x = all + (k - gap) * size + b, *y = all + k * size + b, was = *x;
                    *x = *y, *y = was;
                }
}

int ffs(int bits) { return bits ? __builtin_ctz((u32)bits) + 1 : 0; }

// The console's clock as it is (no time zone), as FATX stores it. Seconds since 1970.
long long time(long long *out)
{
    LARGE_INTEGER now;
    KeQuerySystemTime(&now);
    long long seconds = now.QuadPart / 10000000 - 11644473600ll;
    if (out) *out = seconds;
    return seconds;
}

// Names are always UTF-8, which the library does itself; these would be for others.
char *setlocale(int category, const char *locale) { return NULL; }
size_t __locale_mb_cur_max(void) { return 1; }
size_t mbstowcs(void *to, const char *from, size_t n) { return ~0u; }
int mbtowc(void *to, const char *from, size_t n) { return -1; }
int wctomb(char *to, int c) { return -1; }

// 64-bit division, as the compiler calls it (the target is MinGW, see ntfs.lib).
u64 divide(u64 a, u64 b) __asm__("___udivdi3");
u64 divide(u64 a, u64 b)
{
    if (b >> 32) {
        u64 quotient = 0, rest = 0;
        for (int i = 63; i >= 0; i--) {
            rest = rest << 1 | (a >> i & 1);
            if (rest >= b) rest -= b, quotient |= 1ull << i;
        }
        return quotient;
    }
    u32 by = (u32)b, high = (u32)(a >> 32), low = (u32)a, top = high / by, rest = high % by;
    __asm__("divl %2" : "+a"(low), "+d"(rest) : "r"(by) : "cc");
    return (u64)top << 32 | low;
}
u64 rest(u64 a, u64 b) __asm__("___umoddi3");
u64 rest(u64 a, u64 b) { return a - divide(a, b) * b; }
long long rest_signed(long long a, long long b) __asm__("___moddi3");
long long divide_signed(long long a, long long b) __asm__("___divdi3");
long long divide_signed(long long a, long long b)
{
    u64 quotient = divide(a < 0 ? -(u64)a : (u64)a, b < 0 ? -(u64)b : (u64)b);
    return (a < 0) != (b < 0) ? -(long long)quotient : (long long)quotient;
}
long long rest_signed(long long a, long long b) { return a - divide_signed(a, b) * b; }
