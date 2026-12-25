/* ini.h: the plugins' settings, "KEY = value" lines.
 *
 * Read from E:\Cerbios\cerbios.ini and then E:\Cerbios\Plugins\plugins.ini;
 * the last matching line wins, so plugins.ini overrides cerbios.ini. Put
 * plugin keys in plugins.ini: Cerbios rewrites cerbios.ini when its settings
 * are saved and drops every key it does not know. cerbios.ini is still read
 * so that keys already there keep working.
 *
 *     char *ini = ini_load();             // NULL: neither file, or no memory
 *     bool on = ini_bool(ini, "KEY", false);   // false: when absent (ini may be NULL)
 *     const char *v = ini_value(ini, "KEY2");  // NULL when absent
 *     ULONG n = 100;
 *     ini_number(v, &n);                       // also ini_ip, ini_choice; n is kept if v is no number
 *     ini_free(ini);
 *
 * ini_save() writes settings to plugins.ini and leaves its other lines alone.
 * ini_load_file() and ini_save_file() do the same with a file of the plugin's own.
 *
 * Keys are matched without regard to case; pass them in upper case. Passive
 * level only (file I/O). Header-only: each plugin is its own DLL. */
#pragma once
#include <xboxkrnl/xboxkrnl.h>
#include <stdbool.h>

#define INI_CERBIOS "\\Device\\Harddisk0\\Partition1\\Cerbios\\cerbios.ini"
#define INI_PLUGINS "\\Device\\Harddisk0\\Partition1\\Cerbios\\Plugins\\plugins.ini"
#define INI_FILE_MAX (64 * 1024)  // per file; .19's cerbios.ini is 9.3 KB

static inline char ini_upper(char c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
static inline bool ini_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// Appends the file at path to text[*used..], up to INI_FILE_MAX bytes, then a newline.
static inline void ini_append(char *text, ULONG *used, const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtOpenFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, FILE_SHARE_READ,
                               FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
        return;
    LARGE_INTEGER offset = { .QuadPart = 0 };
    if (NT_SUCCESS(NtReadFile(file, NULL, NULL, NULL, &io, text + *used, INI_FILE_MAX, &offset))) {
        *used += io.Information;
        text[(*used)++] = '\n';  // a last line without one stays its own line
    }
    NtClose(file);
}

static inline char *ini_load(void)
{
    char *text = ExAllocatePool(2 * (INI_FILE_MAX + 1) + 1);
    if (!text) return NULL;
    ULONG used = 0;
    ini_append(text, &used, INI_CERBIOS);
    ini_append(text, &used, INI_PLUGINS);
    text[used] = 0;
    return text;
}

// One file alone, by its NT path. Empty text when it is not there.
static inline char *ini_load_file(const char *path)
{
    char *text = ExAllocatePool(INI_FILE_MAX + 2);
    if (!text) return NULL;
    ULONG used = 0;
    ini_append(text, &used, path);
    text[used] = 0;
    return text;
}

static inline void ini_free(char *text)
{
    if (text) ExFreePool(text);
}

// The value after "KEY =" on the last line that sets key, or NULL.
static inline const char *ini_value(const char *text, const char *key)
{
    const char *found = NULL;
    if (!text) return NULL;
    for (const char *line = text; *line;) {
        const char *at = line, *k = key;
        while (ini_space(*at)) at++;
        while (*k && ini_upper(*at) == *k) at++, k++;
        while (!*k && ini_space(*at)) at++;
        if (!*k && *at == '=') {
            for (at++; ini_space(*at); at++) ;
            found = at;
        }
        while (*line && *line != '\n') line++;
        if (*line) line++;
    }
    return found;
}

// key's number for a front port (0-3): KEY1..KEY4 for one port, else KEY for
// all of them; NULL when neither line has a number.
static inline const char *ini_port_value(const char *text, const char *key, int front)
{
    char own[40];
    ULONG n = 0;
    while (key[n] && n < sizeof own - 2) own[n] = key[n], n++;
    own[n] = (char)('1' + front), own[n + 1] = 0;
    const char *v = ini_value(text, own);
    if (!v || *v < '0' || *v > '9') v = ini_value(text, key);
    return v && *v >= '0' && *v <= '9' ? v : NULL;
}

// True, 1, Yes, On (any case)
static inline bool ini_is_true(const char *value)
{
    char first = ini_upper(value[0]), second = ini_upper(value[1]);
    return first == 'T' || first == '1' || first == 'Y' || (first == 'O' && second == 'N');
}

// False, 0, No, Off (any case)
static inline bool ini_is_false(const char *value)
{
    char first = ini_upper(value[0]), second = ini_upper(value[1]);
    return first == 'F' || first == '0' || first == 'N' || (first == 'O' && second == 'F');
}

// key's switch: fallback when it is absent, else whether its value is a true one.
static inline bool ini_bool(const char *text, const char *key, bool fallback)
{
    const char *value = ini_value(text, key);
    return value ? ini_is_true(value) : fallback;
}

// The readers below take ini_value's result (NULL allowed) and leave *out
// alone, returning false, when the value is not one of theirs.

// A decimal number, 0 or more; one too large stays above 100 million.
static inline bool ini_number(const char *value, ULONG *out)
{
    if (!value || *value < '0' || *value > '9') return false;
    ULONG n = 0;
    for (; *value >= '0' && *value <= '9'; value++)
        if (n < 100000000) n = n * 10 + (ULONG)(*value - '0');
    *out = n;
    return true;
}

// An address, "a.b.c.d".
static inline bool ini_ip(const char *value, unsigned char out[4])
{
    unsigned char ip[4];
    if (!value) return false;
    for (int i = 0; i < 4; i++) {
        ULONG n;
        if (!ini_number(value, &n) || n > 255) return false;
        while (*value >= '0' && *value <= '9') value++;
        if (i < 3 && *value++ != '.') return false;
        ip[i] = (unsigned char)n;
    }
    for (int i = 0; i < 4; i++) out[i] = ip[i];
    return true;
}

// One of count names (any case): its index.
static inline bool ini_choice(const char *value, const char *const *names, ULONG count, ULONG *out)
{
    for (ULONG i = 0; value && i < count; i++) {
        ULONG n = 0;
        while (names[i][n] && ini_upper(value[n]) == ini_upper(names[i][n])) n++;
        if (names[i][n]) continue;
        *out = i;
        return true;
    }
    return false;
}

// One switch alone, the file read for it: false when absent.
static inline bool ini_flag(const char *key)
{
    char *text = ini_load();
    bool on = ini_bool(text, key, false);
    ini_free(text);
    return on;
}

// The value's place on the last line of text that sets key: from *start to
// *end (up to a space, a comment or the line's end; a space after a comma does
// not end it: "A, B" is one value). whole: only a comment or the line's end.
static inline bool ini_find(const char *text, ULONG length, const char *key, bool whole, ULONG *start, ULONG *end)
{
    bool found = false;
    for (ULONG line = 0; line < length;) {
        ULONG at = line, next = line;
        while (next < length && text[next] != '\n') next++;
        const char *k = key;
        while (at < next && ini_space(text[at])) at++;
        while (*k && at < next && ini_upper(text[at]) == *k) at++, k++;
        while (at < next && ini_space(text[at])) at++;
        if (!*k && at < next && text[at] == '=') {
            for (at++; at < next && (text[at] == ' ' || text[at] == '\t'); at++) ;
            *start = at;
            for (bool comma = false; at < next && text[at] != ';' && text[at] != '#' && (whole ? text[at] != '\r' : comma || !ini_space(text[at])); at++)
                if (!ini_space(text[at])) comma = text[at] == ',';
            *end = at;
            found = true;
        }
        line = next + 1;
    }
    return found;
}

typedef struct INI_SETTING {
    const char *key, *value;  // key in upper case
    bool whole;               // the old value may have spaces: all of its line is replaced
} INI_SETTING;

static inline ULONG ini_length(const char *s)
{
    ULONG n = 0;
    while (s[n]) n++;
    return n;
}

// Sets the keys in the file at path (made if there is none; its folder must exist). The file is only
// written once all of it was read, and in place: it is never empty meanwhile.
// It is open to nobody else until done; another plugin saving now is waited for.
static inline bool ini_save_file(const char *path, const INI_SETTING *settings, ULONG count)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    NTSTATUS status;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    for (int tries = 0;; tries++) {
        status = NtCreateFile(&file, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &attributes, &io, NULL,
                              FILE_ATTRIBUTE_NORMAL, 0, 3 /* FILE_OPEN_IF */,
                              FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
        if (status != (NTSTATUS)0xC0000043L /* sharing violation */ || tries == 10) break;
        LARGE_INTEGER wait = { .QuadPart = -20 * 10000 };
        KeDelayExecutionThread(KernelMode, FALSE, &wait);
    }
    if (!NT_SUCCESS(status)) return false;
    ULONG room = 0;  // what the edits can add: a line each, "KEY = value", and a missing line end
    for (ULONG i = 0; i < count; i++) room += ini_length(settings[i].key) + ini_length(settings[i].value) + 7;
    char *text = ExAllocatePool(INI_FILE_MAX + room);
    LARGE_INTEGER at = { .QuadPart = 0 };
    ULONG length = 0;
    status = text ? NtReadFile(file, NULL, NULL, NULL, &io, text, INI_FILE_MAX, &at) : STATUS_UNSUCCESSFUL;
    bool ok = NT_SUCCESS(status) || status == (NTSTATUS)0xC0000011L;  // end of file: a new one
    if (NT_SUCCESS(status)) length = io.Information;
    if (length >= INI_FILE_MAX) ok = false;  // perhaps not all of it
    for (ULONG s = 0; ok && s < count; s++) {
        const char *value = settings[s].value;
        ULONG start, end, size = ini_length(value);
        if (!ini_find(text, length, settings[s].key, settings[s].whole, &start, &end)) {
            if (length && text[length - 1] != '\n') text[length++] = '\r', text[length++] = '\n';
            for (const char *k = settings[s].key; *k;) text[length++] = *k++;
            text[length++] = ' ', text[length++] = '=', text[length++] = ' ';
            start = end = length;
            text[length++] = '\r', text[length++] = '\n';
        }
        ULONG tail = length - end;
        if (start + size > end) for (ULONG i = tail; i--;) text[start + size + i] = text[end + i];
        else for (ULONG i = 0; i < tail; i++) text[start + size + i] = text[end + i];
        for (ULONG i = 0; i < size; i++) text[start + i] = value[i];
        length = start + size + tail;
    }
    if (ok) {
        at.QuadPart = 0;
        ok = NT_SUCCESS(NtWriteFile(file, NULL, NULL, NULL, &io, text, length, &at)) && io.Information == length;
        FILE_END_OF_FILE_INFORMATION size = { .EndOfFile = { .QuadPart = length } };
        if (ok) ok = NT_SUCCESS(NtSetInformationFile(file, &io, &size, sizeof size, FileEndOfFileInformation));
    }
    if (text) ExFreePool(text);
    NtClose(file);
    return ok;
}

static inline bool ini_save(const INI_SETTING *settings, ULONG count)  // in plugins.ini
{
    return ini_save_file(INI_PLUGINS, settings, count);
}
