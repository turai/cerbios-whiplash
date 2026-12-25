#include "lzx.h"
#include <stdio.h>
#include <stdlib.h>

static bool roundtrip(const char *name, Bytes data)
{
    Bytes packed = lzx_compress(data.data, data.size), back;
    bool ok = lzx_decompress(packed.data, packed.size, &back) && bytes_equal(back, data);
    printf("%-28s %8zu -> %8zu  %s\n", name, data.size, packed.size, ok ? "ok" : "FAILED");
    bytes_free(&packed);
    if (ok) bytes_free(&back);
    return ok;
}

int main(void)
{
    bool ok = true;
    const char *kernels[] = { "../res/5838-ex/krnl.img", "../res/4034-ex/krnl.img" };
    for (int i = 0; i < 2; i++) {
        Bytes kernel;
        if (!file_read(kernels[i], &kernel)) continue;
        ok &= roundtrip(kernels[i], kernel);
        bytes_free(&kernel);
    }

    Bytes empty = { 0 }, one = bytes_copy((const u8 *)"\7", 1), zeros = bytes_new(100000), pattern = bytes_new(70000);
    for (u32 i = 0; i < pattern.size; i++) pattern.data[i] = (u8)(i * 7 % 251);
    ok &= roundtrip("empty", empty);
    ok &= roundtrip("one byte", one);
    ok &= roundtrip("zeros", zeros);
    ok &= roundtrip("pattern", pattern);
    return ok ? 0 : 1;
}
