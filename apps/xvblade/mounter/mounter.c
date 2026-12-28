// SPDX-License-Identifier: GPL-3.0-or-later
/* mounter.c: the program in the default.xbe that "xvbx -m" puts next to an
 * image. It mounts the .iso or .cci in its own folder (or the two parts of a
 * split one) as the DVD drive and restarts the console, which then starts the
 * game. Cerbios only: docs/cerbios-vdisk.md.
 *
 * build.sh makes it src/mounter.bin: plain code for address 0x11000, starting
 * with the addresses of the entry point and of the kernel imports. xvbx wraps
 * it into an XBE (src/mounter.rs). No writable data: all of it is on the stack. */

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef struct { u16 length, max; const char *text; } String;
typedef struct { void *root; const String *name; u32 flags; } Object;
typedef struct { u32 status, information; } Status;

typedef struct {  // FILE_DIRECTORY_INFORMATION
    u32 next, index, times_and_sizes[12], attributes, name_length;
    char name[256];
} Entry;
_Static_assert(__builtin_offsetof(Entry, name) == 0x40, "as the kernel fills it");

typedef struct {  // Cerbios' mount request
    u8 parts, media, pad[2];
    String part[8], link;
} Mount;
_Static_assert(sizeof(Mount) == 0x4C, "as Cerbios reads it");
#define VDISK_MOUNT 0x0CE52B01u

#define STD __attribute__((stdcall))
#define SYNCHRONIZE 0x100000u
#define GENERIC_READ 0x80000000u
#define FOLDER 0x10u

void start(void);
struct imports;
extern const struct imports imports;
__attribute__((section(".head"), used)) static const void *const head[2] = { start, &imports };

// The kernel replaces each ordinal with the address.
#define ORDINAL(n) ((void *)(0x80000000u | (n)))
struct imports {
    u32 STD (*NtClose)(void *);
    u32 STD (*NtDeviceIoControlFile)(void *, void *, void *, void *, Status *, u32, void *, u32, void *, u32);
    u32 STD (*NtOpenFile)(void **, u32, Object *, Status *, u32, u32);
    u32 STD (*NtQueryDirectoryFile)(void *, void *, void *, void *, Status *, void *, u32, u32, String *, u8);
    void STD (*HalReturnToFirmware)(u32);
    const String *XeImageFileName;
    void *end;
};
__attribute__((section(".imports"))) const struct imports imports = {
    ORDINAL(187), ORDINAL(196), ORDINAL(202), ORDINAL(207), ORDINAL(49), ORDINAL(326), 0,
};
// Read as volatile: the compiler must not take the ordinals for the values.
#define KERNEL(name) (((const volatile struct imports *)&imports)->name)

static String string(const char *text)
{
    u32 n = 0;
    while (text[n]) n++;
    return (String){ (u16)n, (u16)(n + 1), text };
}

static void *open(const char *path, u32 access, u32 options)
{
    String name = string(path);
    Object object = { 0, &name, 0x40 };  // case-insensitive
    Status status;
    void *file;
    return (int)KERNEL(NtOpenFile)(&file, access | SYNCHRONIZE, &object, &status, 3, options | 0x20) < 0 ? 0 : file;
}

static u32 lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : (u8)c; }

// 'D' for an .iso, 'd' (compressed) for a .cci, 0 for other files.
static u8 media_of(const char *name, u32 n)
{
    if (n < 5 || name[n - 4] != '.') return 0;
    u32 ext = lower(name[n - 3]) << 16 | lower(name[n - 2]) << 8 | lower(name[n - 1]);
    return ext == ('i' << 16 | 's' << 8 | 'o') ? 'D' : ext == ('c' << 16 | 'c' << 8 | 'i') ? 'd' : 0;
}

// Finds the image in the folder and mounts it.
static void mount(void)
{
    char path[2][0x208], *part = path[0], *other = path[1];
    const String *self = KERNEL(XeImageFileName);
    u32 folder = self->length;
    while (folder && self->text[folder - 1] != '\\') folder--;
    if (!folder || folder > 0x100) return;
    for (u32 i = 0; i < folder; i++) part[i] = other[i] = self->text[i];
    part[folder] = 0;

    void *dir = open(part, 1, 1);  // to list a directory
    if (!dir) return;
    Entry entry;
    Status status;
    Mount request;
    for (u32 i = 0; i < sizeof request; i++) ((volatile u8 *)&request)[i] = 0;
    u32 n = 0;
    for (u8 first = 1; !request.media; first = 0) {
        if ((int)KERNEL(NtQueryDirectoryFile)(dir, 0, 0, 0, &status, &entry, sizeof entry, 1, 0, first) < 0) break;
        n = entry.name_length;
        if (n < sizeof entry.name && !(entry.attributes & FOLDER)) request.media = media_of(entry.name, n);
    }
    KERNEL(NtClose)(dir);
    if (!request.media) return;
    for (u32 i = 0; i < n; i++) part[folder + i] = other[folder + i] = entry.name[i];
    n += folder;
    part[n] = other[n] = 0;

    // Game.1.iso and Game.2.iso, whichever came first
    request.parts = 1;
    char *digit = &part[n - 5];
    if (digit[-1] == '.' && (*digit == '1' || *digit == '2')) {
        other[n - 5] = *digit ^ 3;
        void *file = open(other, GENERIC_READ, 0x40);  // not a directory
        if (file) {
            KERNEL(NtClose)(file);
            request.parts = 2;
            part[n - 5] = '1', other[n - 5] = '2';
        }
    }
    request.part[0] = string(part);
    if (request.parts == 2) request.part[1] = string(other);
    request.link = string("\\Device\\CdRom0");
    void *vdisk = open("\\Device\\Virtual0\\Image0", GENERIC_READ, 0x40);
    if (!vdisk) return;  // not Cerbios
    KERNEL(NtDeviceIoControlFile)(vdisk, 0, 0, 0, &status, VDISK_MOUNT, &request, sizeof request, 0, 0);
    KERNEL(NtClose)(vdisk);
}

// Mounted, the quick reboot starts the game; if not, the dashboard.
void start(void)
{
    mount();
    for (;;) KERNEL(HalReturnToFirmware)(2);
}
