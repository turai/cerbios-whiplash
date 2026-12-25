// backdrop.c: the pre-rendered frame and orb (cache.c) on E:, made on the
// first open for a screen size and streamed onto the screen afterwards.
#include "overlay.h"
#include "render.h"

#define CACHE_DIR "\\Device\\Harddisk0\\Partition1\\Cerbios\\overlay"
#define CHUNK 32768
#define FILE_CREATE_ 2
#define FILE_OPEN_IF_ 3
#define FILE_DIRECTORY_FILE_ 1

// --- what render.h asks of us -------------------------------------------------

void *render_alloc(u32 bytes) { return ExAllocatePool(bytes); }
void render_free(void *block) { ExFreePool(block); }
bool render_read(void *file, u32 offset, void *buffer, u32 length) { return file_read(file, offset, buffer, length); }
bool render_write(void *file, const void *buffer, u32 length)
{
    IO_STATUS_BLOCK io;
    LARGE_INTEGER end = { .QuadPart = -1 };  // FILE_WRITE_TO_END_OF_FILE
    return NT_SUCCESS(NtWriteFile(file, NULL, NULL, NULL, &io, (PVOID)buffer, length, &end)) && io.Information == length;
}

static HANDLE create(const char *path, ULONG disposition, ULONG options, ACCESS_MASK access)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE handle;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtCreateFile(&handle, access | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                                 disposition, options | FILE_SYNCHRONOUS_IO_NONALERT)))
        return NULL;
    return handle;
}

static void cache_path(char *out, u32 width, u32 height)
{
    const char *dir = CACHE_DIR "\\backdrop-";
    u32 n = 0;
    while (*dir) out[n++] = *dir++;
    u32 v[2] = { width, height };
    for (int k = 0; k < 2; k++) {
        char digits[8];
        int d = 0;
        do digits[d++] = (char)('0' + v[k] % 10); while ((v[k] /= 10) && d < 8);
        while (d) out[n++] = digits[--d];
        if (!k) out[n++] = 'x';
    }
    const char *ext = ".ovc";
    while (*ext) out[n++] = *ext++;
    out[n] = 0;
}

static bool build(const char *path, u32 width, u32 height)
{
    HANDLE dir = create(CACHE_DIR, FILE_OPEN_IF_, FILE_DIRECTORY_FILE_, GENERIC_READ);
    if (dir) NtClose(dir);
    HANDLE settings3 = file_open(DASH_DATA "settings3.xip"), mainmenu5 = file_open(DASH_DATA "mainmenu5.xip");
    HANDLE out = create(path, FILE_CREATE_, FILE_NON_DIRECTORY_FILE, GENERIC_WRITE);
    ULONGLONG t0 = KeQueryPerformanceCounter();
    bool ok = settings3 && mainmenu5 && out && cache_build(settings3, mainmenu5, out, width, height);
    ULONGLONG t1 = KeQueryPerformanceCounter(), f = KeQueryPerformanceFrequency();
    file_close(settings3);
    file_close(mainmenu5);
    if (out) {
        if (!ok) {  // a half-written cache must not be used next time
            FILE_DISPOSITION_INFORMATION gone = { TRUE };
            IO_STATUS_BLOCK io;
            NtSetInformationFile(out, &io, &gone, sizeof gone, FileDispositionInformation);
        }
        NtClose(out);
    }
    note("backdrop %ux%u %s in %u ms", width, height, ok ? "made" : "FAILED", (u32)(t1 - t0) / ((u32)f / 1000));
    return ok;
}

static inline u32 get(const Screen *s, const u8 *p)
{
    if (s->bpp == 32) return *(const u32 *)p;
    u32 v = *(const u16 *)p;
    if (s->bpp == 16) return (v >> 11 & 31) << 19 | (v >> 5 & 63) << 10 | (v & 31) << 3;
    return (v >> 10 & 31) << 19 | (v >> 5 & 31) << 11 | (v & 31) << 3;
}

static inline void put(const Screen *s, u8 *p, u32 rgb)
{
    if (s->bpp == 32) *(u32 *)p = rgb | 0xFF000000u;
    else if (s->bpp == 16) *(u16 *)p = (u16)((rgb >> 8 & 0xF800) | (rgb >> 5 & 0x07E0) | (rgb >> 3 & 0x1F));
    else *(u16 *)p = (u16)((rgb >> 9 & 0x7C00) | (rgb >> 6 & 0x03E0) | (rgb >> 3 & 0x1F));
}

// A premultiplied pixel over the screen's.
static inline u32 over(u32 under, u32 argb)
{
    u32 na = 255 - (argb >> 24), out = 0;
    for (int shift = 0; shift < 24; shift += 8) {
        u32 v = (under >> shift & 255) * na / 255 + (argb >> shift & 255);
        out |= (v > 255 ? 255 : v) << shift;
    }
    return out;
}

// Reads the cache in CHUNK pieces: next(n) gives n contiguous bytes.
typedef struct Stream { HANDLE file; u8 *buffer; u32 offset, start, end; } Stream;

static const u8 *next(Stream *s, u32 n)
{
    if (s->end - s->start < n) {
        u32 keep = s->end - s->start;
        for (u32 i = 0; i < keep; i++) s->buffer[i] = s->buffer[s->start + i];
        IO_STATUS_BLOCK io;
        LARGE_INTEGER at = { .QuadPart = s->offset };
        if (!NT_SUCCESS(NtReadFile(s->file, NULL, NULL, NULL, &io, s->buffer + keep, CHUNK - keep, &at))) return NULL;
        s->offset += io.Information;
        s->start = 0, s->end = keep + io.Information;
        if (s->end < n) return NULL;
    }
    const u8 *p = s->buffer + s->start;
    s->start += n;
    return p;
}

bool backdrop_draw(const Screen *screen)
{
    char path[96];
    cache_path(path, screen->width, screen->height);
    if (!file_exists(path) && !build(path, screen->width, screen->height)) return false;
    Stream s = { file_open(path), ExAllocatePool(CHUNK), 0, 0, 0 };
    bool ok = s.file && s.buffer;
    const u32 *head = ok ? (const u32 *)next(&s, 12) : NULL;
    ok = head && head[0] == 0x3143564F && head[1] == screen->width && head[2] == screen->height;
    u32 size = screen->bpp == 32 ? 4 : 2;
    for (u32 y = 0; ok && y < screen->height; y++) {
        const u16 *runs = (const u16 *)next(&s, 2);
        if (!runs) { ok = false; break; }
        for (u32 r = *runs; ok && r; r--) {
            const u16 *run = (const u16 *)next(&s, 4);
            if (!run || run[0] + run[1] > screen->width) { ok = false; break; }
            u32 x = run[0], n = run[1];
            u8 *p = screen->bits + y * screen->pitch + x * size;
            while (n) {  // a run can be longer than a chunk
                u32 take = n < CHUNK / 8 ? n : CHUNK / 8;
                const u32 *pixels = (const u32 *)next(&s, take * 4);
                if (!pixels) { ok = false; break; }
                for (u32 i = 0; i < take; i++, p += size) put(screen, p, over(get(screen, p), pixels[i]));
                n -= take;
            }
        }
    }
    if (!ok) note("backdrop %s unreadable", path);
    if (s.buffer) ExFreePool(s.buffer);
    file_close(s.file);
    return ok;
}
