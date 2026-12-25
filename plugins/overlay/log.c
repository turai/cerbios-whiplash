// log.c: E:\Cerbios\overlay.log (copied from usbpad's logger). perf.dll builds
// it in too, as perf.log (perf/overlay.lib).
#include "overlay.h"

#ifndef LOG_NAME
#define LOG_NAME "overlay"
#endif
#define LOG_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\" LOG_NAME ".log"
#define LOG_KEEP_BYTES 65536
#define FILE_OPEN_IF_ 3
#define FILE_OVERWRITE_IF_ 5

static bool log_started;

static void put(char *line, ULONG *used, ULONG capacity, char c)
{
    if (*used + 1 < capacity) line[(*used)++] = c;
}

static void put_number(char *line, ULONG *used, ULONG capacity, ULONG value, ULONG base, int width)
{
    char digits[12];
    int count = 0;
    do digits[count++] = "0123456789abcdef"[value % base]; while ((value /= base) && count < 12);
    while (count < width && count < 12) digits[count++] = '0';
    while (count) put(line, used, capacity, digits[--count]);
}

static bool open_log(HANDLE *file, ULONG disposition)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    RtlInitAnsiString(&name, LOG_FILE);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return NT_SUCCESS(NtCreateFile(file, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &attributes, &io, NULL,
                                   FILE_ATTRIBUTE_NORMAL, 3 /* shared: two threads may log at once */, disposition,
                                   FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE));
}

void note(const char *text, ...)
{
    char line[256];
    ULONG used = 0;
    const char *prefix = LOG_NAME ": ";
    while (*prefix) put(line, &used, sizeof line, *prefix++);
    __builtin_va_list args;
    __builtin_va_start(args, text);
    for (; *text; text++) {
        if (*text != '%') {
            put(line, &used, sizeof line, *text);
            continue;
        }
        int width = 0;
        while (*++text >= '0' && *text <= '9') width = width * 10 + *text - '0';
        if (*text == 's') {
            for (const char *s = __builtin_va_arg(args, const char *); s && *s; s++) put(line, &used, sizeof line, *s);
        } else if (*text == 'u') {
            put_number(line, &used, sizeof line, __builtin_va_arg(args, ULONG), 10, width);
        } else if (*text == 'x') {
            put_number(line, &used, sizeof line, __builtin_va_arg(args, ULONG), 16, width);
        } else {
            break;
        }
    }
    __builtin_va_end(args);
    put(line, &used, sizeof line, '\n');
    line[used] = 0;
    DbgPrint("%s", line);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    HANDLE file;
    IO_STATUS_BLOCK io;
    if (!open_log(&file, FILE_OPEN_IF_)) return;
    if (!log_started) {
        FILE_STANDARD_INFORMATION standard;
        if (NT_SUCCESS(NtQueryInformationFile(file, &io, &standard, sizeof standard, FileStandardInformation)) &&
            standard.EndOfFile.QuadPart > LOG_KEEP_BYTES) {
            NtClose(file);
            if (!open_log(&file, FILE_OVERWRITE_IF_)) return;
        }
        log_started = true;
    }
    LARGE_INTEGER end = { .QuadPart = -1 };
    NtWriteFile(file, NULL, NULL, NULL, &io, line, used, &end);
    NtClose(file);
}

