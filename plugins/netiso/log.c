#include <xboxkrnl/xboxkrnl.h>
#include "log.h"

// The running title's stats, rewritten while it runs; the next boot moves
// them into the log.
#define SNAPSHOT_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\netiso-title.log"
#define FILE_OPEN_ 1
#define FILE_OVERWRITE_IF_ 5

static void put(char *line, ULONG *used, ULONG capacity, char c)
{
    if (*used + 1 < capacity) line[(*used)++] = c;
}

static void put_number(char *line, ULONG *used, ULONG capacity, ULONG value, ULONG base, int width)
{
    char digits[12];
    int count = 0;
    do digits[count++] = "0123456789abcdef"[value % base]; while ((value /= base) && count < 12);
    while (count < width) digits[count++] = '0';
    while (count) put(line, used, capacity, digits[--count]);
}

static ULONG format(char *line, ULONG capacity, const char *text, __builtin_va_list args)
{
    ULONG used = 0;
    for (; *text; text++) {
        if (*text != '%') { put(line, &used, capacity, *text); continue; }
        int width = 0;
        while (*++text >= '0' && *text <= '9') width = width * 10 + *text - '0';
        switch (*text) {
        case 's': for (const char *s = __builtin_va_arg(args, const char *); s && *s; s++) put(line, &used, capacity, *s); break;
        case 'u': put_number(line, &used, capacity, __builtin_va_arg(args, ULONG), 10, width); break;
        case 'x': put_number(line, &used, capacity, __builtin_va_arg(args, ULONG), 16, width); break;
        case '%': put(line, &used, capacity, '%'); break;
        default: return used;
        }
    }
    return used;
}

static bool open_file_as(HANDLE *file, const char *path, ACCESS_MASK access, ULONG disposition)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return NT_SUCCESS(NtCreateFile(file, access | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL, 0,
                                   disposition, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE));
}

static char snapshot[2048];
static ULONG snapshot_used;

void snapshot_begin(void) { snapshot_used = 0; }

void snapshot_line(const char *text, ...)
{
    __builtin_va_list args;
    __builtin_va_start(args, text);
    snapshot_used += format(snapshot + snapshot_used, sizeof snapshot - 1 - snapshot_used, text, args);
    __builtin_va_end(args);
    if (snapshot_used < sizeof snapshot - 1) snapshot[snapshot_used++] = '\n';
}

void snapshot_save(void)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    HANDLE file;
    IO_STATUS_BLOCK io;
    if (!open_file_as(&file, SNAPSHOT_FILE, FILE_WRITE_DATA, FILE_OVERWRITE_IF_)) return;
    NtWriteFile(file, NULL, NULL, NULL, &io, snapshot, snapshot_used, NULL);
    NtClose(file);
}

void snapshot_restore(void)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    HANDLE file;
    IO_STATUS_BLOCK io;
    if (!open_file_as(&file, SNAPSHOT_FILE, FILE_READ_DATA, FILE_OPEN_)) return;
    NTSTATUS status = NtReadFile(file, NULL, NULL, NULL, &io, snapshot, sizeof snapshot, NULL);
    NtClose(file);
    ULONG length = NT_SUCCESS(status) ? (ULONG)io.Information : 0;
    if (!length) return;
    snapshot[length - 1] = 0;  // the last line's end: note() makes one
    note("%s", snapshot);
    if (open_file_as(&file, SNAPSHOT_FILE, FILE_WRITE_DATA, FILE_OVERWRITE_IF_)) NtClose(file);  // emptied: moved
}
