// titleoverlay: serve a title's disc files from the HDD.
//
// When a file on the disc is opened, and E:\Cerbios\titleoverlay\<TITLEID>\ has
// a file at the same path, that file is opened instead. A file that is not on
// the disc at all can be added the same way, folders too. Works for the real
// drive, a Cerbios virtual disc (ISO/CCI on the HDD) and netiso alike, because
// it acts on opens, not on sectors.
//
// The game sees one merged disc:
//   - opens (IoCreateFile: behind NtCreateFile, NtOpenFile and the kernel's own
//     XBE load, so default.xbe can be replaced too) go to the HDD file if there
//     is one;
//   - attribute queries (NtQueryFullAttributesFile: GetFileAttributes) answer
//     for the HDD file;
//   - folder listings (NtQueryDirectoryFile) give the disc's entries, with the
//     sizes of replaced files, then the HDD's entries the disc does not have.
//     A folder that only the HDD has opens from the HDD.
// Disc names longer than FATX allows (42) are mapped to short HDD names in
// names.txt (see load_names).
//
// Each function is hooked with a jump at its entry; plugins load before the
// kernel loads the title's XBE. The title is recognised by the certificate of
// the disc's own default.xbe, read the first time it is opened (Cerbios' title
// id is not set yet then).
//
// Not covered: opens relative to a handle other than XAPI's DOS devices
// directory (passed on unchanged), and listings in another information class
// than FileDirectoryInformation (the disc's only).
#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"

#define OVERLAY_ROOT "\\Device\\Harddisk0\\Partition1\\Cerbios\\titleoverlay\\"
#define LOG_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\titleoverlay.log"
#define DISC_ROOT "\\Device\\CdRom0\\"  // the disc for titles and the dashboard alike
#define DOS_DEVICES ((HANDLE)-3)  // ObDosDevicesDirectory()
#define MAX_PATH_ 300
#define LOG_OPENS 400  // disc opens logged per boot, and as many redirects (each line is written out at once)

#define FILE_OPEN_ 1
#define FILE_OPEN_IF_ 3
#define FILE_OVERWRITE_IF_ 5
#define FILE_DIRECTORY_FILE_ 0x01
#define FILE_SYNCHRONOUS_IO_NONALERT_ 0x20
#define FILE_NON_DIRECTORY_FILE_ 0x40
#define FILE_DIRECTORY_INFORMATION_ 1
#define FILE_ATTRIBUTE_DIRECTORY_ 0x10
#define STATUS_NO_SUCH_FILE_ ((NTSTATUS)0xC000000F)
#define WRITE_ACCESS (0x2u | 0x4u | 0x10u | 0x100u | 0x10000u | 0x40000000u | 0x10000000u)

typedef NTSTATUS(NTAPI *IoCreateFile_t)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER,
                                         ULONG, ULONG, ULONG, ULONG, ULONG);
typedef NTSTATUS(NTAPI *NtClose_t)(HANDLE);
typedef NTSTATUS(NTAPI *NtQueryDirectoryFile_t)(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG,
                                                 FILE_INFORMATION_CLASS, POBJECT_STRING, BOOLEAN);
typedef NTSTATUS(NTAPI *NtQueryFullAttributesFile_t)(POBJECT_ATTRIBUTES, PFILE_NETWORK_OPEN_INFORMATION);

/* ---------------------------------------------------------------- hooks */

typedef struct {
    ULONG ordinal;
    unsigned char prologue[9];  // whole instructions, copied to the trampoline
    ULONG length;
    void *target;
    unsigned char trampoline[16];  // the prologue, then a jump back
    unsigned char *entry;
} Hook;

static NTSTATUS NTAPI hooked_create(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG,
                                    ULONG, ULONG, ULONG, ULONG);
static NTSTATUS NTAPI hooked_close(HANDLE);
static NTSTATUS NTAPI hooked_query_directory(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG,
                                             FILE_INFORMATION_CLASS, POBJECT_STRING, BOOLEAN);
static NTSTATUS NTAPI hooked_query_attributes(POBJECT_ATTRIBUTES, PFILE_NETWORK_OPEN_INFORMATION);

static Hook hooks[] = {
    // push ebp; mov ebp,esp; sub esp,48h
    { 66, { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x48 }, 6, (void *)hooked_create },
    // push ebp; mov ebp,esp; push ecx; push ebx; push esi
    { 187, { 0x55, 0x8B, 0xEC, 0x51, 0x53, 0x56 }, 6, (void *)hooked_close },
    // push ebp; mov ebp,esp; push ecx; push ebx
    { 207, { 0x55, 0x8B, 0xEC, 0x51, 0x53 }, 5, (void *)hooked_query_directory },
    // push ebp; mov ebp,esp; sub esp,0A0h
    { 210, { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xA0, 0x00, 0x00, 0x00 }, 9, (void *)hooked_query_attributes },
};
#define HOOK_COUNT (sizeof hooks / sizeof hooks[0])

#define original_create ((IoCreateFile_t)(void *)hooks[0].trampoline)
#define original_close ((NtClose_t)(void *)hooks[1].trampoline)
#define original_query_directory ((NtQueryDirectoryFile_t)(void *)hooks[2].trampoline)
#define original_query_attributes ((NtQueryFullAttributesFile_t)(void *)hooks[3].trampoline)

static void(NTAPI *patch_kernel)(void *, const void *, unsigned long);
static HAL_SHUTDOWN_REGISTRATION shutdown;

/* ---------------------------------------------------------------- state */

static enum { UNKNOWN, ACTIVE, OFF } state;  // the title's overlay folder: not looked for yet, there, none
static char root[64];                        // OVERLAY_ROOT + "XXXXXXXX\"
static ULONG root_length;
static LONG logged, logged_redirects;
static bool log_fresh;  // a title with an overlay started: its first line starts the file afresh

// names.txt in the title's folder: "disc path = HDD path" per line, both relative
// to the disc's root and the title's folder, for disc names FATX cannot hold.
#define MAX_NAMES 256
#define MAX_NAMES_FILE 65536
typedef struct { const char *disc, *hdd; ULONG disc_length, hdd_length; } Name;
static Name *names;
static ULONG name_count;

// A disc folder open for listing whose folder the overlay has too.
#define MAX_DIRS 32
#define MAX_MASK 64
typedef struct {
    HANDLE disc, overlay;  // disc 0 = free slot
    bool overlay_phase;    // the disc's entries are done
    bool overlay_started;  // the overlay folder has been asked once (with the mask)
    bool returned;         // some entry was given to the game
    NTSTATUS disc_end;     // the disc's status when it ran out
    bool has_mask;
    char mask[MAX_MASK];
    USHORT mask_length;
    char rest[MAX_PATH_];  // the folder's path from the disc root, no trailing backslash
    ULONG rest_length;
} Dir;
static Dir *dirs;
static LONG dir_count;

static ULONG lock(void)
{
    ULONG flags;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags)::"memory");
    return flags;
}

static void unlock(ULONG flags) { __asm__ volatile("push %0; popf" ::"r"(flags) : "cc", "memory"); }

/* ------------------------------------------------------------------ log */

static void put(char *line, ULONG *used, ULONG capacity, char c)
{
    if (*used + 1 < capacity) line[(*used)++] = c;
}

// %s (C string), %S (ANSI_STRING *), %x (hex, 8 digits)
static void note(const char *text, ...)
{
    char line[400];
    ULONG used = 0;
    __builtin_va_list args;
    __builtin_va_start(args, text);
    for (; *text; text++) {
        if (*text != '%') {
            put(line, &used, sizeof line, *text);
            continue;
        }
        text++;
        if (*text == 's') {
            for (const char *s = __builtin_va_arg(args, const char *); s && *s; s++) put(line, &used, sizeof line, *s);
        } else if (*text == 'S') {
            const ANSI_STRING *s = __builtin_va_arg(args, const ANSI_STRING *);
            for (ULONG i = 0; s && i < s->Length; i++) put(line, &used, sizeof line, s->Buffer[i]);
        } else if (*text == 'x') {
            ULONG v = __builtin_va_arg(args, ULONG);
            for (int shift = 28; shift >= 0; shift -= 4) put(line, &used, sizeof line, "0123456789abcdef"[(v >> shift) & 15]);
        }
    }
    __builtin_va_end(args);
    put(line, &used, sizeof line, '\n');
    line[used] = 0;
    DbgPrint("titleoverlay: %s", line);
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;

    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    RtlInitAnsiString(&name, LOG_FILE);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    // Straight to the kernel's IoCreateFile, not through the hook.
    if (!NT_SUCCESS(original_create(&file, FILE_APPEND_DATA | SYNCHRONIZE, &attributes, &io, NULL,
                                    FILE_ATTRIBUTE_NORMAL, 3 /* shared: two threads may log at once */, log_fresh ? FILE_OVERWRITE_IF_ : FILE_OPEN_IF_,
                                    FILE_SYNCHRONOUS_IO_NONALERT_ | FILE_NON_DIRECTORY_FILE_, 0)))
        return;
    log_fresh = false;
    LARGE_INTEGER end = { .QuadPart = -1 };  // append (a NULL offset writes at 0)
    NtWriteFile(file, NULL, NULL, NULL, &io, line, used, &end);
    NtFlushBuffersFile(file, &io);  // xemu gets killed: keep the size on disk
    original_close(file);
}

/* ---------------------------------------------------------------- paths */

static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static bool same(const char *a, ULONG a_length, const char *b, ULONG b_length)
{
    if (a_length != b_length) return false;
    for (ULONG i = 0; i < a_length; i++)
        if (lower(a[i]) != lower(b[i])) return false;
    return true;
}

static bool equals(const char *s, ULONG length, const char *lowercase)
{
    ULONG i = 0;
    for (; i < length && lowercase[i]; i++)
        if (lower(s[i]) != lowercase[i]) return false;
    return i == length && !lowercase[i];
}

// Is D: the disc? In a title started from the disc it links to \Device\CdRom0; in the
// dashboard or a title started from the HDD it is that program's own folder. Asked
// once the link exists (it is made after plugins load).
static bool d_is_disc(void)
{
    static int known = -1;
    if (known >= 0) return known;
    ANSI_STRING link_name;
    OBJECT_ATTRIBUTES attributes;
    HANDLE link;
    RtlInitAnsiString(&link_name, "\\??\\D:");
    InitializeObjectAttributes(&attributes, &link_name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtOpenSymbolicLinkObject(&link, &attributes))) return false;
    char buffer[MAX_PATH_];
    ANSI_STRING target = { .Length = 0, .MaximumLength = sizeof buffer, .Buffer = buffer };
    NTSTATUS status = NtQuerySymbolicLinkObject(link, &target, NULL);
    original_close(link);
    if (!NT_SUCCESS(status)) return false;
    known = equals(target.Buffer, target.Length, "\\device\\cdrom0") ||
            equals(target.Buffer, target.Length, "\\device\\cdrom0\\");
    note("D: is %S%s", &target, known ? " (the disc)" : "");
    return known;
}

// Length of the disc prefix name starts with ("\Device\CdRom0\", "\??\D:\", "D:\"), or 0.
// A name that is the disc root itself ("D:\" or "\??\D:") gives its whole length.
static ULONG disc_prefix(const ANSI_STRING *name)
{
    static const char *const prefixes[] = { "\\device\\cdrom0\\", "\\??\\d:\\", "d:\\", "\\device\\cdrom0", "\\??\\d:",
                                            "d:" };
    for (unsigned p = 0; p < sizeof prefixes / sizeof prefixes[0]; p++) {
        ULONG i = 0;
        const char *s = prefixes[p];
        while (s[i] && i < name->Length && lower(name->Buffer[i]) == s[i]) i++;
        if (!s[i] && (s[i - 1] == '\\' || i == name->Length)) return p == 0 || p == 3 || d_is_disc() ? i : 0;
    }
    return 0;
}

// The disc path (from the disc root) of a name the hooks get, or NULL.
static const char *disc_rest(const OBJECT_ATTRIBUTES *attributes, ULONG *length)
{
    const ANSI_STRING *name = attributes ? attributes->ObjectName : NULL;
    // XAPI opens "d:\..." relative to the DOS devices directory; other relative opens are passed on.
    if (!name || !name->Buffer || (attributes->RootDirectory && attributes->RootDirectory != DOS_DEVICES)) return NULL;
    ULONG prefix = disc_prefix(name);
    if (!prefix) return NULL;
    *length = name->Length - prefix;
    return name->Buffer + prefix;
}

// The HDD name for a disc path (relative to the disc's root), from names.txt.
static const Name *find_name(const char *rest, ULONG length)
{
    for (ULONG n = 0; n < name_count; n++)
        if (same(names[n].disc, names[n].disc_length, rest, length)) return &names[n];
    return NULL;
}

// Is this HDD path (relative to the title's folder) a target in names.txt, or names.txt itself?
static bool hidden_name(const char *rest, ULONG length)
{
    if (equals(rest, length, "names.txt")) return true;
    for (ULONG n = 0; n < name_count; n++)
        if (same(names[n].hdd, names[n].hdd_length, rest, length)) return true;
    return false;
}

// Builds into out (MAX_PATH_) the full HDD path for a disc path, names.txt applied. 0 if too long.
static USHORT overlay_path(const char *rest, ULONG length, char *out)
{
    const Name *mapped = find_name(rest, length);
    if (mapped) rest = mapped->hdd, length = mapped->hdd_length;
    if (root_length + length >= MAX_PATH_) return 0;
    for (ULONG i = 0; i < root_length; i++) out[i] = root[i];
    for (ULONG i = 0; i < length; i++) out[root_length + i] = rest[i];
    ULONG total = root_length + length;
    if (total && out[total - 1] == '\\') total--;  // the root folder itself
    return (USHORT)total;
}

// Builds into out (MAX_PATH_) "folder\name" (or just name in the root). 0 if too long.
static ULONG join(const char *folder, ULONG folder_length, const char *name, ULONG name_length, char *out)
{
    if (folder_length + 1 + name_length >= MAX_PATH_) return 0;
    ULONG used = 0;
    for (ULONG i = 0; i < folder_length; i++) out[used++] = folder[i];
    if (folder_length) out[used++] = '\\';
    for (ULONG i = 0; i < name_length; i++) out[used++] = name[i];
    return used;
}

static NTSTATUS open_read(HANDLE *file, const ANSI_STRING *name, ULONG options)
{
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    InitializeObjectAttributes(&attributes, (PANSI_STRING)name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return original_create(file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, NULL, 0, FILE_SHARE_READ, FILE_OPEN_,
                           FILE_SYNCHRONOUS_IO_NONALERT_ | options, 0);
}

static NTSTATUS attributes_of(char *path, USHORT length, FILE_NETWORK_OPEN_INFORMATION *information)
{
    ANSI_STRING name = { .Length = length, .MaximumLength = length, .Buffer = path };
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    return original_query_attributes(&attributes, information);
}

// Has the disc this path (from its root)?
static bool on_disc(const char *rest, ULONG length)
{
    char path[MAX_PATH_];
    ULONG prefix = sizeof DISC_ROOT - 1;
    if (prefix + length >= MAX_PATH_) return false;
    for (ULONG i = 0; i < prefix; i++) path[i] = DISC_ROOT[i];
    for (ULONG i = 0; i < length; i++) path[prefix + i] = rest[i];
    FILE_NETWORK_OPEN_INFORMATION information;
    return NT_SUCCESS(attributes_of(path, (USHORT)(prefix + length), &information));
}

/* ---------------------------------------------------------------- title */

// The title id in the certificate of the XBE at name, or 0.
static ULONG xbe_title_id(const ANSI_STRING *name)
{
    HANDLE file;
    if (!NT_SUCCESS(open_read(&file, name, FILE_NON_DIRECTORY_FILE_))) return 0;
    ULONG id = 0;
    unsigned char *header = ExAllocatePool(4096);
    IO_STATUS_BLOCK io;
    LARGE_INTEGER at = { .QuadPart = 0 };
    if (header && NT_SUCCESS(NtReadFile(file, NULL, NULL, NULL, &io, header, 4096, &at)) && io.Information >= 0x200 &&
        header[0] == 'X' && header[1] == 'B' && header[2] == 'E' && header[3] == 'H') {
        ULONG base = *(ULONG *)(header + 0x104), cert = *(ULONG *)(header + 0x118) - base;
        if (cert + 12 <= io.Information) id = *(ULONG *)(header + cert + 8);
    }
    if (header) ExFreePool(header);
    original_close(file);
    return id;
}

static bool blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// One "disc = hdd" line, cut in place (the text stays allocated for the boot).
static void add_name(char *line)
{
    char *equal = line;
    while (*equal && *equal != '=') equal++;
    if (!*equal || name_count >= MAX_NAMES) return;
    char *disc = line, *hdd = equal + 1, *end = equal;
    while (blank(*disc) || *disc == '\\') disc++;
    while (end > disc && blank(end[-1])) end--;
    ULONG disc_length = (ULONG)(end - disc);
    while (blank(*hdd) || *hdd == '\\') hdd++;
    for (end = hdd; *end; end++) ;
    while (end > hdd && blank(end[-1])) end--;
    ULONG hdd_length = (ULONG)(end - hdd);
    if (!disc_length || !hdd_length || *disc == '#' || *disc == ';') return;
    names[name_count++] = (Name){ disc, hdd, disc_length, hdd_length };
}

static void load_names(void)
{
    char path[96];
    ULONG used = 0;
    for (ULONG i = 0; i < root_length; i++) path[used++] = root[i];
    for (const char *s = "names.txt"; *s; s++) path[used++] = *s;
    path[used] = 0;
    ANSI_STRING name;
    HANDLE file;
    RtlInitAnsiString(&name, path);
    if (!NT_SUCCESS(open_read(&file, &name, FILE_NON_DIRECTORY_FILE_))) return;

    char *text = ExAllocatePool(MAX_NAMES_FILE + 1);
    names = ExAllocatePool(sizeof(Name) * MAX_NAMES);
    IO_STATUS_BLOCK io;
    LARGE_INTEGER at = { .QuadPart = 0 };
    if (text && names && NT_SUCCESS(NtReadFile(file, NULL, NULL, NULL, &io, text, MAX_NAMES_FILE, &at))) {
        text[io.Information] = 0;
        for (char *line = text, *end; *line; line = end) {
            for (end = line; *end && *end != '\n'; end++) ;
            if (*end) *end++ = 0;
            add_name(line);
        }
    }
    original_close(file);
    note("names.txt: %x names", name_count);
}

// First open of the disc's default.xbe: find the title and its overlay folder.
static void choose_overlay(const ANSI_STRING *xbe)
{
    ULONG id = xbe_title_id(xbe);
    if (!id) return;  // no disc (yet): the dashboard may look again once one is in
    state = OFF;
    root_length = 0;
    for (const char *s = OVERLAY_ROOT; *s; s++) root[root_length++] = *s;
    for (int shift = 28; shift >= 0; shift -= 4) root[root_length++] = "0123456789ABCDEF"[(id >> shift) & 15];
    root[root_length] = 0;  // the folder itself, for the check below

    ANSI_STRING folder;
    HANDLE handle;
    RtlInitAnsiString(&folder, root);
    if (NT_SUCCESS(open_read(&handle, &folder, FILE_DIRECTORY_FILE_))) {
        original_close(handle);
        dirs = ExAllocatePool(sizeof(Dir) * MAX_DIRS);
        if (dirs) {
            for (ULONG i = 0; i < MAX_DIRS; i++) dirs[i].disc = NULL;
            state = ACTIVE;
            log_fresh = true;  // the log is this title's (the dashboard's own disc checks don't wipe it)
        }
    }
    root[root_length++] = '\\';
    root[root_length] = 0;
    if (state == ACTIVE) {
        note("title %x: %s", id, root);
        load_names();
    }
}

/* ------------------------------------------------------------- folders */

static void track(HANDLE disc, HANDLE overlay, const char *rest, ULONG length)
{
    while (length && rest[length - 1] == '\\') length--;
    ULONG flags = lock();
    Dir *dir = NULL;
    for (ULONG i = 0; i < MAX_DIRS && !dir; i++)
        if (!dirs[i].disc) dir = &dirs[i];
    if (dir) {
        dir->overlay = overlay;
        dir->disc = disc;
        dir_count++;
    }
    unlock(flags);
    if (!dir) {
        original_close(overlay);
        note("more than %x folders open: one lists the disc only", MAX_DIRS);
        return;
    }
    dir->overlay_phase = dir->overlay_started = dir->returned = dir->has_mask = false;
    dir->disc_end = STATUS_NO_MORE_FILES;
    dir->rest_length = length;
    for (ULONG i = 0; i < length; i++) dir->rest[i] = rest[i];
}

static Dir *find_dir(HANDLE disc)
{
    if (!disc || !dir_count) return NULL;  // 0 marks the free slots
    for (ULONG i = 0; i < MAX_DIRS; i++)
        if (dirs[i].disc == disc) return &dirs[i];
    return NULL;
}

static NTSTATUS NTAPI hooked_close(HANDLE handle)
{
    HANDLE overlay = NULL;
    if (dir_count) {
        ULONG flags = lock();
        Dir *dir = find_dir(handle);
        if (dir) {
            overlay = dir->overlay;
            dir->disc = NULL;
            dir_count--;
        }
        unlock(flags);
    }
    if (overlay) original_close(overlay);
    return original_close(handle);
}

typedef FILE_DIRECTORY_INFORMATION Entry;
#define ENTRY_NAME_OFFSET __builtin_offsetof(FILE_DIRECTORY_INFORMATION, FileName)

static ULONG entry_size(const Entry *entry)
{
    return entry->NextEntryOffset ? entry->NextEntryOffset : (ENTRY_NAME_OFFSET + entry->FileNameLength + 7) & ~7u;
}

// Disc entries: a file the overlay replaces gets the overlay file's sizes.
static void fix_sizes(const Dir *dir, unsigned char *buffer)
{
    for (Entry *entry = (Entry *)buffer;; entry = (Entry *)((unsigned char *)entry + entry->NextEntryOffset)) {
        if (!(entry->FileAttributes & FILE_ATTRIBUTE_DIRECTORY_)) {
            char rest[MAX_PATH_], path[MAX_PATH_];
            ULONG length = join(dir->rest, dir->rest_length, entry->FileName, entry->FileNameLength, rest);
            USHORT path_length = length ? overlay_path(rest, length, path) : 0;
            FILE_NETWORK_OPEN_INFORMATION information;
            if (path_length && NT_SUCCESS(attributes_of(path, path_length, &information))) {
                entry->EndOfFile = information.EndOfFile;
                entry->AllocationSize = information.AllocationSize;
            }
        }
        if (!entry->NextEntryOffset) break;
    }
}

// Overlay entries: drop those the disc has (already listed) and names.txt's own; returns bytes kept.
static ULONG keep_new(const Dir *dir, unsigned char *buffer)
{
    unsigned char *write = buffer, *last = NULL;
    for (Entry *entry = (Entry *)buffer;;) {
        ULONG size = entry_size(entry);
        bool more = entry->NextEntryOffset != 0;
        char rest[MAX_PATH_];
        ULONG length = join(dir->rest, dir->rest_length, entry->FileName, entry->FileNameLength, rest);
        if (length && !hidden_name(rest, length) && !on_disc(rest, length)) {
            if (write != (unsigned char *)entry)
                for (ULONG i = 0; i < size; i++) write[i] = ((unsigned char *)entry)[i];
            if (last) ((Entry *)last)->NextEntryOffset = (ULONG)(write - last);
            last = write;
            write += size;
        }
        if (!more) break;
        entry = (Entry *)((unsigned char *)entry + size);
    }
    if (!last) return 0;
    ((Entry *)last)->NextEntryOffset = 0;
    return (ULONG)(last - buffer) + ENTRY_NAME_OFFSET + ((Entry *)last)->FileNameLength;
}

static NTSTATUS NTAPI hooked_query_directory(HANDLE handle, HANDLE event, PIO_APC_ROUTINE apc, PVOID context,
                                             PIO_STATUS_BLOCK io, PVOID buffer, ULONG length,
                                             FILE_INFORMATION_CLASS class, POBJECT_STRING mask, BOOLEAN restart)
{
    Dir *dir = find_dir(handle);
    if (!dir || class != FILE_DIRECTORY_INFORMATION_ || apc)
        return original_query_directory(handle, event, apc, context, io, buffer, length, class, mask, restart);

    if (restart) dir->overlay_phase = dir->overlay_started = dir->returned = false;
    if (mask && mask->Buffer && !dir->overlay_started && !dir->overlay_phase) {  // the file system keeps the first one
        dir->has_mask = mask->Length <= MAX_MASK;
        dir->mask_length = dir->has_mask ? mask->Length : 0;
        for (ULONG i = 0; i < dir->mask_length; i++) dir->mask[i] = mask->Buffer[i];
    }

    if (!dir->overlay_phase) {
        NTSTATUS status = original_query_directory(handle, event, NULL, context, io, buffer, length, class, mask,
                                                   restart);
        if (status == STATUS_PENDING) return status;  // asynchronous handle: not merged
        if (NT_SUCCESS(status)) {
            dir->returned = true;
            fix_sizes(dir, buffer);
            return status;
        }
        if (status != STATUS_NO_MORE_FILES && status != STATUS_NO_SUCH_FILE_) return status;
        dir->overlay_phase = true;
        dir->disc_end = status;
    }

    // The overlay folder's entries the disc does not have.
    for (;;) {
        ANSI_STRING overlay_mask = { .Length = dir->mask_length, .MaximumLength = dir->mask_length, .Buffer = dir->mask };
        bool first = !dir->overlay_started;
        dir->overlay_started = true;
        NTSTATUS status = original_query_directory(dir->overlay, NULL, NULL, NULL, io, buffer, length, class,
                                                   first && dir->has_mask ? &overlay_mask : NULL, first);
        if (!NT_SUCCESS(status)) {
            if (status == STATUS_NO_MORE_FILES || status == STATUS_NO_SUCH_FILE_)
                status = dir->returned ? STATUS_NO_MORE_FILES : dir->disc_end;
            io->Status = status;
            io->Information = 0;
            if (event) NtSetEvent(event, NULL);
            return status;
        }
        ULONG kept = keep_new(dir, buffer);
        if (kept) {
            dir->returned = true;
            io->Information = kept;
            if (event) NtSetEvent(event, NULL);
            return status;
        }
    }
}

/* ----------------------------------------------------------- open, query */

static NTSTATUS NTAPI hooked_create(PHANDLE handle, ACCESS_MASK access, POBJECT_ATTRIBUTES attributes,
                                    PIO_STATUS_BLOCK io, PLARGE_INTEGER allocation, ULONG file_attributes,
                                    ULONG share, ULONG disposition, ULONG create_options, ULONG options)
{
    ULONG rest_length;
    const char *rest = disc_rest(attributes, &rest_length);
    if (!rest) {
        HANDLE directory = attributes ? attributes->RootDirectory : NULL;
        if (state == ACTIVE && directory && directory != DOS_DEVICES && attributes->ObjectName &&
            InterlockedIncrement(&logged) <= LOG_OPENS)
            note("relative to %x: %S", (ULONG)directory, attributes->ObjectName);
        return original_create(handle, access, attributes, io, allocation, file_attributes, share, disposition,
                               create_options, options);
    }
    const ANSI_STRING *name = attributes->ObjectName;
    if (state == UNKNOWN && equals(rest, rest_length, "default.xbe")) choose_overlay(name);
    if (state != ACTIVE || disposition != FILE_OPEN_ || (access & WRITE_ACCESS))
        return original_create(handle, access, attributes, io, allocation, file_attributes, share, disposition,
                               create_options, options);

    char path[MAX_PATH_];
    USHORT path_length = overlay_path(rest, rest_length, path);
    ANSI_STRING replacement = { .Length = path_length, .MaximumLength = path_length, .Buffer = path };
    OBJECT_ATTRIBUTES redirected = { .RootDirectory = NULL, .ObjectName = &replacement,
                                     .Attributes = attributes->Attributes | OBJ_CASE_INSENSITIVE };

    // A file: the overlay's if it has one.
    if (path_length && !(create_options & FILE_DIRECTORY_FILE_)) {
        NTSTATUS status = original_create(handle, access, &redirected, io, allocation, file_attributes, share,
                                          disposition, create_options | FILE_NON_DIRECTORY_FILE_, options);
        if (NT_SUCCESS(status)) {
            if (InterlockedIncrement(&logged_redirects) <= LOG_OPENS) note("%S -> overlay", name);
            return status;
        }
    }

    NTSTATUS status = original_create(handle, access, attributes, io, allocation, file_attributes, share, disposition,
                                      create_options, options);
    if (path_length && (create_options & FILE_DIRECTORY_FILE_)) {
        if (NT_SUCCESS(status)) {
            // A disc folder: list the overlay's folder after it, if there is one.
            HANDLE overlay;
            if (NT_SUCCESS(open_read(&overlay, &replacement, FILE_DIRECTORY_FILE_))) track(*handle, overlay, rest, rest_length);
        } else {
            // A folder only the overlay has.
            NTSTATUS hdd = original_create(handle, access, &redirected, io, allocation, file_attributes, share,
                                           disposition, create_options, options);
            if (NT_SUCCESS(hdd)) {
                if (InterlockedIncrement(&logged_redirects) <= LOG_OPENS) note("%S -> overlay (folder)", name);
                return hdd;
            }
        }
    }
    if (InterlockedIncrement(&logged) <= LOG_OPENS)
        note("%S %x%s", name, (ULONG)status, create_options & FILE_DIRECTORY_FILE_ ? " (folder)" : "");
    return status;
}

static NTSTATUS NTAPI hooked_query_attributes(POBJECT_ATTRIBUTES attributes, PFILE_NETWORK_OPEN_INFORMATION information)
{
    ULONG rest_length;
    const char *rest = state == ACTIVE ? disc_rest(attributes, &rest_length) : NULL;
    if (rest) {
        char path[MAX_PATH_];
        USHORT path_length = overlay_path(rest, rest_length, path);
        if (path_length && NT_SUCCESS(attributes_of(path, path_length, information))) return STATUS_SUCCESS;
    }
    return original_query_attributes(attributes, information);
}

/* ----------------------------------------------------------------- entry */

static void put_jump(unsigned char *out, const void *at, const void *target)
{
    ULONG displacement = (ULONG)target - ((ULONG)at + 5);
    out[0] = 0xE9;
    for (int i = 0; i < 4; i++) out[1 + i] = (unsigned char)(displacement >> (8 * i));
}

// A quick reboot keeps kernel code but not plugin memory: the jumps must go before it.
static VOID NTAPI on_shutdown(PHAL_SHUTDOWN_REGISTRATION registration)
{
    (void)registration;
    for (ULONG h = 0; h < HOOK_COUNT; h++)
        if (hooks[h].entry) patch_kernel(hooks[h].entry, hooks[h].prologue, hooks[h].length);
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    patch_kernel = info->patch_bytes;

    // All four or none.
    unsigned char *code[HOOK_COUNT];
    for (ULONG h = 0; h < HOOK_COUNT; h++) {
        code[h] = info->kexport(hooks[h].ordinal);
        if (!code[h]) return STATUS_UNSUCCESSFUL;
        if (code[h][0] == 0xE9) patch_kernel(code[h], hooks[h].prologue, hooks[h].length);  // left by a crash
        for (ULONG i = 0; i < hooks[h].length; i++) {
            if (code[h][i] != hooks[h].prologue[i]) {
                DbgPrint("titleoverlay: export %lu is not the known build, not hooking\n", hooks[h].ordinal);
                return STATUS_UNSUCCESSFUL;
            }
        }
    }

    for (ULONG h = 0; h < HOOK_COUNT; h++) {
        Hook *hook = &hooks[h];
        for (ULONG i = 0; i < hook->length; i++) hook->trampoline[i] = hook->prologue[i];
        put_jump(hook->trampoline + hook->length, hook->trampoline + hook->length, code[h] + hook->length);
        hook->entry = code[h];
    }
    shutdown.NotificationRoutine = on_shutdown;
    HalRegisterShutdownNotification(&shutdown, TRUE);

    for (ULONG h = 0; h < HOOK_COUNT; h++) {
        unsigned char jump[9];
        put_jump(jump, code[h], hooks[h].target);
        for (ULONG i = 5; i < hooks[h].length; i++) jump[i] = 0x90;
        patch_kernel(code[h], jump, hooks[h].length);
    }
    return STATUS_SUCCESS;
}
