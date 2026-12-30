// fatfsd: what the compiler and FatFs expect of a C library.
#include <string.h>

typedef unsigned long long u64;
typedef unsigned int u32;

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *x = a, *y = b;
    for (; n; x++, y++, n--)
        if (*x != *y) return *x - *y;
    return 0;
}

char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c) return (char *)s;
        if (!*s) return NULL;
    }
}

/* 64-bit division, as the compiler calls it. FatFs only divides by 32-bit
 * numbers (sectors per cluster and the like). */
u64 __attribute__((stdcall)) divide(u64 a, u64 b) __asm__("__aulldiv");
u64 __attribute__((stdcall)) divide(u64 a, u64 b)
{
    u32 by = (u32)b, high = (u32)(a >> 32), low = (u32)a, top = 0, rest = high;
    if (b >> 32) return 0;
    if (high >= by) top = high / by, rest = high % by;
    __asm__("divl %2" : "+a"(low), "+d"(rest) : "r"(by) : "cc");
    return (u64)top << 32 | low;
}
