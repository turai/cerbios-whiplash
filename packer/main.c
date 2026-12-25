#include "bios.h"
#include "cerbios.h"
#include <stdio.h>
#include <stdlib.h>

[[noreturn]] static void usage(const char *self)
{
    fprintf(stderr,
            "usage:\n"
            "  %s unpack <bios.bin> <mcpx.bin> [outdir]\n"
            "  %s keys <bios.bin> <mcpx.bin>\n"
            "  %s lzx <file> <offset> <size> <out>\n"
            "  %s cerbios-unpack <cerbios.bin> <dir>\n"
            "  %s cerbios-pack <dir> <out.bin> [256K|512K|1M]\n",
            self, self, self, self, self);
    exit(1);
}

static bool is(const char *a, const char *b) { return !strcmp(a, b); }

int main(int argc, char **argv)
{
    if (argc < 2) usage(argv[0]);
    const char *command = argv[1];
    bool ok = false;

    if (is(command, "unpack") && argc >= 4)
        ok = bios_unpack(argv[2], argv[3], argc > 4 ? argv[4] : "unpacked");
    else if (is(command, "keys") && argc >= 4)
        ok = bios_keys(argv[2], argv[3]);
    else if (is(command, "lzx") && argc >= 6)
        ok = lzx_extract(argv[2], strtoul(argv[3], NULL, 0), strtoul(argv[4], NULL, 0), argv[5]);
    else if (is(command, "cerbios-unpack") && argc >= 4)
        ok = cerbios_unpack(argv[2], argv[3]);
    else if (is(command, "cerbios-pack") && argc >= 4)
        ok = cerbios_pack(argv[2], argv[3]) && (argc < 5 || cerbios_mirror(argv[3], argv[4]));
    else
        usage(argv[0]);

    return ok ? 0 : 1;
}
