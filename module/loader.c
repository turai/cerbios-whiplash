#include "kernel.h"
#include "plugin.h"
#include "cerbios.h"

// Plugins load at title start: the overlay's call to the title's vdisk
// setup (CERBIOS_BUILD title_start_call / title_start_setup) is redirected.
#define PLUGIN_MEMORY_LOWEST  0x00000000u
#define PLUGIN_MEMORY_HIGHEST 0xFFFFFFFFu  // anywhere: the kernel places it at the top of RAM

#define PLUGIN_DIRECTORY "\\Device\\Harddisk0\\Partition1\\Cerbios\\Plugins"
#define LOADING_FLAG     PLUGIN_DIRECTORY "\\.loading"

#define LOG_DIRECTORY    "\\Device\\Harddisk0\\Partition1\\Cerbios"

#define MAX_PLUGINS   32
#define MAX_NAME      64
#define MAX_FILE_SIZE (4u << 20)
#define PAGE          4096u
#define LOADER_LOG_BYTES 4096
#define LOG_KEEP_BYTES   65536  // a plugin's log longer than this starts over, the old one is kept once

#define STATUS_NAME_INVALID ((NTSTATUS)0xC0000033)
#define FILE_NETWORK_OPEN_INFORMATION 0x22
#define FILE_DIRECTORY_INFORMATION 1
#define FILE_RENAME_INFORMATION 10

static u32 length_of(const char *s)
{
    u32 n = 0;
    while (s[n]) n++;
    return n;
}

static void copy(void *destination, const void *source, u32 length)
{
    u8 *to = destination;
    const u8 *from = source;
    while (length--) *to++ = *from++;
}

static void fill(void *destination, u8 value, u32 length)
{
    u8 *to = destination;
    while (length--) *to++ = value;
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static int compare_names(const char *a, const char *b)
{
    while (*a && lower(*a) == lower(*b)) a++, b++;
    return (u8)lower(*a) - (u8)lower(*b);
}

static int is_dll(const char *name, u32 length)
{
    return length > 4 && name[length - 4] == '.' && lower(name[length - 3]) == 'd'
        && lower(name[length - 2]) == 'l' && lower(name[length - 1]) == 'l';
}

static void ansi_string(ANSI_STRING *string, char *text)
{
    string->Buffer = text;
    string->Length = (u16)length_of(text);
    string->MaximumLength = string->Length + 1;
}

#define LOG_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\loader.log"
#define RECOVERY_LOG_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\loader-recovery.log"

static const char *log_path = LOG_FILE;
static void write_log(void);

static char *log_buffer;  // LOADER_LOG_BYTES, ~130 a plugin; only while the plugins are loaded
static u32 log_length;

static void log_text(const char *text)
{
    DbgPrint_fn()(text);
    while (log_buffer && *text && log_length < LOADER_LOG_BYTES) log_buffer[log_length++] = *text++;
}

static void log_hex(u32 value)
{
    char text[11] = "0x";
    for (int i = 0; i < 8; i++) text[2 + i] = "0123456789abcdef"[value >> (28 - i * 4) & 15];
    text[10] = 0;
    log_text(text);
}

static void log_value(const char *label, u32 value)
{
    log_text(label);
    log_hex(value);
    log_text("\n");
}

#ifdef HOSTTEST
static u32 unprotect_code(void) { return 0; }
static void protect_code(u32 state) { (void)state; }
#else
static u32 unprotect_code(void)
{
    u32 flags, cr0;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags));
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 & ~0x10000u));
    return flags | (cr0 & 0x10000u);
}

static void protect_code(u32 state)
{
    u32 cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 | (state & 0x10000u)));
    if (state & 0x200) __asm__ volatile("sti");
}
#endif

static void NTAPI patch_bytes(void *destination, const void *source, unsigned long length)
{
    u32 state = unprotect_code();
    copy(destination, source, length);
    protect_code(state);
}

static void *NTAPI patch_branch(void *site, void *target)
{
    u8 *instruction = site;
    if (*instruction != 0xE8 && *instruction != 0xE9) return 0;
    u32 next = (u32)instruction + 5;
    u32 previous = next + *(u32 *)(instruction + 1);
    u32 displacement = (u32)target - next;
    patch_bytes(instruction + 1, &displacement, 4);
    return (void *)previous;
}

static void *NTAPI export_by_ordinal(unsigned long ordinal) { return kexport(ordinal); }

static NTSTATUS open_path(HANDLE *handle, const char *path, u32 access, u32 share, u32 options)
{
    char buffer[200];
    u32 length = length_of(path);
    if (length >= sizeof buffer) return STATUS_NAME_INVALID;
    copy(buffer, path, length + 1);

    ANSI_STRING name;
    ansi_string(&name, buffer);
    OBJECT_ATTRIBUTES attributes = { 0, &name, OBJ_CASE_INSENSITIVE };
    IO_STATUS_BLOCK io;
    return NtOpenFile_fn()(handle, access, &attributes, &io, share, options);
}

static HANDLE create_file(const char *path, u32 access, u32 share, u32 disposition)
{
    char buffer[200];
    copy(buffer, path, length_of(path) + 1);
    ANSI_STRING name;
    ansi_string(&name, buffer);
    OBJECT_ATTRIBUTES attributes = { 0, &name, OBJ_CASE_INSENSITIVE };
    IO_STATUS_BLOCK io;
    HANDLE file;
    NTSTATUS status = NtCreateFile_fn()(&file, access | SYNCHRONIZE, &attributes, &io, 0, 0x80, share, disposition,
                                        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    return status < 0 ? 0 : file;
}

static bool delete_file(const char *path)
{
    HANDLE file;
    if (open_path(&file, path, DELETE | SYNCHRONIZE, 0,
                  FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE) < 0)
        return false;
    NtClose_fn()(file);
    return true;
}

static NTSTATUS file_size(HANDLE file, s64 *size)
{
    // FATX does not answer FileStandardInformation
    struct { s64 creation, access, write, change, allocation, end; u32 attributes, padding; } info = { 0 };
    IO_STATUS_BLOCK io;
    NTSTATUS status = NtQueryInformationFile_fn()(file, &io, &info, sizeof info, FILE_NETWORK_OPEN_INFORMATION);
    *size = info.end;
    return status;
}

static void *read_file(const char *path, u32 *size)
{
    HANDLE file;
    IO_STATUS_BLOCK io;
    NTSTATUS status = open_path(&file, path, GENERIC_READ | SYNCHRONIZE, FILE_SHARE_READ,
                                FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    if (status < 0) {
        log_value("plugins:   open ", (u32)status);
        return 0;
    }

    s64 end;
    status = file_size(file, &end);
    if (status < 0) log_value("plugins:   query ", (u32)status);

    void *buffer = 0;
    if (status >= 0 && end > 0 && end <= MAX_FILE_SIZE) buffer = ExAllocatePool_fn()((u32)end);
    if (!buffer) log_value("plugins:   no buffer, size ", (u32)end);

    if (buffer) {
        s64 offset = 0;
        status = NtReadFile_fn()(file, 0, 0, 0, &io, buffer, (u32)end, &offset);
        if (status < 0 || io.Information != (u32)end) {
            log_value("plugins:   read ", (u32)status);
            log_value("plugins:   read bytes ", io.Information);
            ExFreePool_fn()(buffer);
            buffer = 0;
        } else {
            *size = (u32)end;
        }
    }
    NtClose_fn()(file);
    return buffer;
}

static void set_loading_flag(void)
{
    HANDLE file = create_file(LOADING_FLAG, GENERIC_WRITE, 0, FILE_OVERWRITE_IF);
    if (file) NtClose_fn()(file);
}

// --- the plugins' logs --------------------------------------------------------

// A loaded plugin. The path lies right behind the PLUGIN_INFO: by where it is, a
// plugin sees which fields this loader knows (plugins/note.c).
typedef struct Plugin {
    struct Plugin *next;
    u32 start, end;    // its code and data
    bool log_checked;  // the log's length was looked at
    PLUGIN_INFO info;
    char path[];       // PLUGIN_DIRECTORY\name.dll
} Plugin;

static Plugin *plugins;

typedef struct Line {
    HANDLE file;  // 0: DbgPrint only
    u32 used;
    char text[256];
} Line;

static void line_out(Line *line)
{
    line->text[line->used] = 0;
    DbgPrint_fn()("%s", line->text);
    s64 end = -1;  // append
    IO_STATUS_BLOCK io;
    if (line->file) NtWriteFile_fn()(line->file, 0, 0, 0, &io, line->text, line->used, &end);
    line->used = 0;
}

static void put(Line *line, char c)
{
    if (line->used == sizeof line->text - 1) line_out(line);
    line->text[line->used++] = c;
}

static void put_text(Line *line, const char *text, u32 length)
{
    while (length--) put(line, *text++);
}

static void put_number(Line *line, u32 value, u32 base, u32 width)
{
    char digits[12];
    u32 count = 0;
    do digits[count++] = "0123456789abcdef"[value % base]; while (value /= base);
    while (count < width && count < sizeof digits) digits[count++] = '0';
    while (count) put(line, digits[--count]);
}

static u32 name_length(const Plugin *plugin) { return length_of(plugin->path) - sizeof PLUGIN_DIRECTORY - 4; }  // no ".dll"

static void log_file(char *path, const Plugin *plugin, const char *ending)
{
    u32 length = name_length(plugin);
    copy(path, LOG_DIRECTORY "\\", sizeof LOG_DIRECTORY);
    copy(path + sizeof LOG_DIRECTORY, plugin->path + sizeof PLUGIN_DIRECTORY, length);
    copy(path + sizeof LOG_DIRECTORY + length, ending, length_of(ending) + 1);
}

static void rename_file(const char *path, char *to)
{
    HANDLE file;
    if (open_path(&file, path, DELETE | SYNCHRONIZE, FILE_SHARE_ALL, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE) < 0) return;
    struct { u32 replace; HANDLE root; ANSI_STRING name; } info = { 0 };
    ansi_string(&info.name, to);
    IO_STATUS_BLOCK io;
    NtSetInformationFile_fn()(file, &io, &info, sizeof info, FILE_RENAME_INFORMATION);
    NtClose_fn()(file);
}

static HANDLE open_log(Plugin *plugin)
{
    char path[sizeof LOG_DIRECTORY + MAX_NAME + 8], old[sizeof path];
    log_file(path, plugin, ".log");
    HANDLE file = create_file(path, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES, FILE_SHARE_ALL, FILE_OPEN_IF);
    if (!file || plugin->log_checked) return file;
    plugin->log_checked = true;
    s64 size;
    if (file_size(file, &size) < 0 || size <= LOG_KEEP_BYTES) return file;
    NtClose_fn()(file);
    log_file(old, plugin, "-old.log");
    delete_file(old);
    rename_file(path, old);
    return create_file(path, FILE_APPEND_DATA | FILE_READ_ATTRIBUTES, FILE_SHARE_ALL, FILE_OVERWRITE_IF);
}

// %s, %S (an ANSI_STRING *), %u, %d, %x and %%; a width for numbers, filled with zeros.
// A line is one write up to 255 characters. Above PASSIVE_LEVEL: DbgPrint only.
static void write_note(u32 caller, bool flush, const char *text, __builtin_va_list args)
{
    Plugin *plugin = plugins;
    while (plugin && (caller < plugin->start || caller >= plugin->end)) plugin = plugin->next;
    if (!plugin) return;

    Line line;
    line.used = 0;
    line.file = KeGetCurrentIrql_fn()() ? 0 : open_log(plugin);
    put_text(&line, plugin->path + sizeof PLUGIN_DIRECTORY, name_length(plugin));
    put_text(&line, ": ", 2);
    for (; *text; text++) {
        if (*text != '%') {
            put(&line, *text);
            continue;
        }
        u32 width = 0;
        while (*++text >= '0' && *text <= '9') width = width * 10 + *text - '0';
        if (!*text) break;
        if (*text == '%') {
            put(&line, '%');
            continue;
        }
        u32 value = __builtin_va_arg(args, u32);
        if (*text == 's') {
            const char *string = (const char *)value;
            if (string) put_text(&line, string, length_of(string));
        } else if (*text == 'S') {
            const ANSI_STRING *string = (const ANSI_STRING *)value;
            if (string) put_text(&line, string->Buffer, string->Length);
        } else {
            if (*text == 'd' && (s32)value < 0) put(&line, '-'), value = -value;
            put_number(&line, value, *text == 'x' ? 16 : 10, width);
        }
    }
    put(&line, '\n');
    line_out(&line);
    if (!line.file) return;
    IO_STATUS_BLOCK io;
    if (flush) NtFlushBuffersFile_fn()(line.file, &io);
    NtClose_fn()(line.file);
}

// The plugin is known by the address the call returns to.
static void note(const char *text, ...)
{
    __builtin_va_list args;
    __builtin_va_start(args, text);
    write_note((u32)__builtin_return_address(0), false, text, args);
    __builtin_va_end(args);
}

static void note_now(const char *text, ...)
{
    __builtin_va_list args;
    __builtin_va_start(args, text);
    write_note((u32)__builtin_return_address(0), true, text, args);
    __builtin_va_end(args);
}

// --- memory for the plugins ---------------------------------------------------

// The plugins' images lie back to back, from the top down, in one row of pages.
// Each page is an allocation of its own, so the ones left over (a plugin whose
// entry fails gives its part back) can be freed.
static u8 *room_low, *room_high;

static void *allocate(u32 size, u32 lowest, u32 highest)
{
    return MmAllocateContiguousMemoryEx_fn()(size, lowest, highest, 0, PAGE_READWRITE);
}

static void reserve_room(u32 size)
{
    room_low = room_high = 0;
    size = (size + PAGE - 1) & ~(PAGE - 1);
    u8 *room = size ? allocate(size, PLUGIN_MEMORY_LOWEST, PLUGIN_MEMORY_HIGHEST) : 0;
    if (!room) return;  // every plugin asks for itself then
    MmFreeContiguousMemory_fn()(room);
    room_low = room_high = room + size;
    while (room_low > room) {
        u32 physical = (u32)(room_low - PAGE) & 0x0FFFFFFF;
        u8 *page = allocate(PAGE, physical, physical + PAGE - 1);
        if (!page) break;
        room_low = page;
    }
}

static u8 *take_room(u32 size)
{
    if (size > (u32)(room_high - room_low)) return allocate(size, PLUGIN_MEMORY_LOWEST, PLUGIN_MEMORY_HIGHEST);
    return room_high -= size;
}

static void give_back(u8 *memory, u32 size)  // the last one taken
{
    if (memory == room_high) room_high += size;
    else MmFreeContiguousMemory_fn()(memory);
}

static void free_rest_of_room(void)
{
    for (; room_low + PAGE <= room_high; room_low += PAGE) MmFreeContiguousMemory_fn()(room_low);
}

// --- loading ------------------------------------------------------------------

#define READ16(p) (*(u16 *)(p))
#define READ32(p) (*(u32 *)(p))

typedef NTSTATUS(NTAPI *PluginEntry)(const PLUGIN_INFO *);

// A plugin's file, and where its parts go. The headers and the relocations are
// not needed once it runs, so only first..end gets memory.
typedef struct Image {
    const u8 *file, *sections;
    u32 count, base, entry, imports, relocations_size;
    const u8 *relocations;
    u32 first, end;  // 32 byte steps
} Image;

static bool read_headers(Image *image, const u8 *file, u32 file_size)
{
    if (file_size < 0x200 || READ16(file) != 0x5A4D) return false;
    u32 nt = READ32(file + 0x3C);
    if (nt > file_size - 0x100 || READ32(file + nt) != 0x4550 || READ16(file + nt + 4) != 0x14C) return false;

    const u8 *optional = file + nt + 24;
    u32 optional_size = READ16(file + nt + 20);
    if (READ16(optional) != 0x10B || READ32(optional + 92) < 6) return false;

    u32 size = READ32(optional + 56), table = READ32(optional + 136), table_size = READ32(optional + 140);
    *image = (Image){ .file = file, .sections = optional + optional_size, .count = READ16(file + nt + 6),
                      .base = READ32(optional + 28), .entry = READ32(optional + 16), .imports = READ32(optional + 104), .first = size };
    if (!size || size > MAX_FILE_SIZE * 2 || nt + 24 + optional_size + image->count * 40 > file_size) return false;

    for (u32 i = 0; i < image->count; i++) {
        const u8 *section = image->sections + i * 40;
        u32 virtual_size = READ32(section + 8), address = READ32(section + 12), raw = READ32(section + 16), offset = READ32(section + 20);
        if (raw > virtual_size && virtual_size) raw = virtual_size;
        if (virtual_size < raw) virtual_size = raw;
        if (address > size || virtual_size > size - address || offset > file_size || raw > file_size - offset) return false;
        if (table_size && address == table) {
            if (table_size > raw) return false;
            image->relocations = file + offset;
            image->relocations_size = table_size;
            continue;
        }
        if (address < image->first) image->first = address;
        if (address + virtual_size > image->end) image->end = address + virtual_size;
    }
    image->first &= ~31u;
    image->end = (image->end + 31) & ~31u;
    if (!image->relocations) log_text("plugins: no relocations\n");
    return image->relocations && image->entry >= image->first && image->entry < image->end;
}

static void apply_relocations(u8 *memory, const Image *image)
{
    u32 delta = (u32)memory - image->base;
    for (const u8 *block = image->relocations, *end = block + image->relocations_size; block + 8 <= end;) {
        u32 page = READ32(block), block_size = READ32(block + 4);
        if (block_size < 8 || block_size > (u32)(end - block)) break;
        for (const u16 *entry = (const u16 *)(block + 8); (const u8 *)entry < block + block_size; entry++) {
            u32 offset = page + (*entry & 0xFFF);
            if (*entry >> 12 == 3 && offset >= image->first && offset <= image->end - 4) *(u32 *)(memory + offset) += delta;
        }
        block += block_size;
    }
}

static bool resolve_imports(u8 *image, u32 table)
{
    if (!table) return true;
    for (u8 *descriptor = image + table; READ32(descriptor + 12); descriptor += 20) {
        const char *dll = (const char *)image + READ32(descriptor + 12);
        if (compare_names(dll, "xboxkrnl.exe")) {
            log_text("plugins: imports from a DLL other than xboxkrnl.exe\n");
            return false;
        }
        u32 lookup_rva = READ32(descriptor) ? READ32(descriptor) : READ32(descriptor + 16);
        u32 *lookup = (u32 *)(image + lookup_rva);
        u32 *address = (u32 *)(image + READ32(descriptor + 16));
        for (; *lookup; lookup++, address++) {
            void *function = *lookup & 0x80000000u ? kexport(*lookup & 0xFFFF) : 0;
            if (!function) {
                log_text("plugins: unresolved kernel import\n");
                return false;
            }
            *address = (u32)function;
        }
    }
    return true;
}

static void load_plugin(const char *directory_path, const Image *image)
{
    u32 path_length = length_of(directory_path) + 1, size = image->end - image->first;
    Plugin *plugin = ExAllocatePool_fn()(sizeof *plugin + path_length);
    if (!plugin) return;
    u8 *room = take_room(size);
    if (!room) {
        log_text("plugins: out of memory\n");
        ExFreePool_fn()(plugin);
        return;
    }
    u8 *memory = room - image->first;  // where the file's address 0 would be
    fill(room, 0, size);
    for (u32 i = 0; i < image->count; i++) {
        const u8 *section = image->sections + i * 40;
        u32 virtual_size = READ32(section + 8), raw = READ32(section + 16);
        if (raw > virtual_size && virtual_size) raw = virtual_size;
        const u8 *from = image->file + READ32(section + 20);
        if (from != image->relocations) copy(memory + READ32(section + 12), from, raw);
    }
    apply_relocations(memory, image);
    log_value("plugins:   at ", (u32)memory);

    copy(plugin->path, directory_path, path_length);
    plugin->start = (u32)room;
    plugin->end = (u32)room + size;
    plugin->log_checked = false;
    plugin->info = (PLUGIN_INFO){ PLUGIN_ABI_VERSION, memory, image->end, plugin->path, export_by_ordinal, patch_branch, patch_bytes,
                                  note, note_now };
    plugin->next = plugins;
    plugins = plugin;

    if (resolve_imports(memory, image->imports)) {
        log_value("plugins:   calling entry at ", (u32)(memory + image->entry));
        write_log();
        NTSTATUS status = ((PluginEntry)(memory + image->entry))(&plugin->info);
        log_value("plugins: entry returned ", (u32)status);
        if (status >= 0) return;
    }
    plugins = plugin->next;
    ExFreePool_fn()(plugin);
    give_back(room, size);
}

#define DRIVE_SETUP_STOCK 0

static bool has_dvd_drive(void)
{
    log_value("plugins: drive setup ", CerbiosConfig->drive_setup);
    return CerbiosConfig->drive_setup == DRIVE_SETUP_STOCK;
}

static bool tray_open(void)
{
    if (!has_dvd_drive()) return false;
    u32 state = 0;
    NTSTATUS status = HalReadSMBusValue_fn()(0x20, 0x03, 0, &state);
    log_value("plugins: tray read status ", (u32)status);
    log_value("plugins: tray state ", state);
    if (status < 0) return false;
    return state & 0x10;
}

/* The retail dashboard (xboxdash.xbe 0x72902) shrinks the kernel code segment
 * so that only the kernel below its INIT section and the title can execute:
 * it finds the kernel's last PE section, and if that is named "INIT" it
 * installs a CS descriptor limited to the start of INIT (the end of the page
 * INIT starts in: measured 0x80049FFF on 3.0.0, 0x80048FFF on 3.1.0).
 * Plugin code lives above that, so any plugin thread, DPC or hook raises a
 * general protection fault on the dashboard as soon as CS is reloaded.
 * Renaming the section makes the check fail and CS stays flat. Nothing else
 * looks the section up by name. */
static void keep_code_segment_flat(void)
{
    u8 *kernel = (u8 *)KERNEL_BASE;
    u32 pe = *(u32 *)(kernel + 0x3C);
    if (pe > 0x400) return;
    u32 sections = *(u16 *)(kernel + pe + 6);
    u32 optional = *(u16 *)(kernel + pe + 20);
    if (!sections) return;
    u8 *last = kernel + pe + 24 + optional + (sections - 1) * 40;
    if (last[0] != 'I' || last[1] != 'N' || last[2] != 'I' || last[3] != 'T' || last[4]) return;
    static const u8 lower_t = 't';
    patch_bytes(last + 3, &lower_t, 1);
    log_text("plugins: renamed kernel INIT section so the dashboard keeps CS flat\n");
}

static int list_plugins(char names[MAX_PLUGINS][MAX_NAME])
{
    HANDLE directory;
    NTSTATUS status = open_path(&directory, PLUGIN_DIRECTORY, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_SHARE_READ,
                                FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT);
    log_value("plugins: open plugin directory ", (u32)status);
    if (status < 0) return 0;

    u32 info[(64 + 256) / 4];
    IO_STATUS_BLOCK io;
    char pattern[] = "*";
    ANSI_STRING mask;
    ansi_string(&mask, pattern);

    int count = 0;
    for (u8 restart = 1; count < MAX_PLUGINS; restart = 0) {
        if (NtQueryDirectoryFile_fn()(directory, 0, 0, 0, &io, info, sizeof info, FILE_DIRECTORY_INFORMATION, &mask, restart) < 0)
            break;
        u8 *entry = (u8 *)info;
        u32 attributes = READ32(entry + 56), length = READ32(entry + 60);
        char *name = (char *)(entry + 64);
        if (attributes & FILE_ATTRIBUTE_DIRECTORY || length >= MAX_NAME || !is_dll(name, length)) continue;
        copy(names[count], name, length);
        names[count++][length] = 0;
    }
    NtClose_fn()(directory);

    for (int i = 1; i < count; i++) {
        for (int j = i; j > 0 && compare_names(names[j - 1], names[j]) > 0; j--) {
            char swap[MAX_NAME];
            copy(swap, names[j], MAX_NAME);
            copy(names[j], names[j - 1], MAX_NAME);
            copy(names[j - 1], swap, MAX_NAME);
        }
    }
    return count;
}

static void scan_and_load(void)
{
    log_value("plugins: boot flags ", CerbiosBootFlags);
    log_value("plugins: title id ", CerbiosTitleId);
    if (CerbiosBootFlags & (CERBIOS_BOOT_RECOVERY | CERBIOS_BOOT_TRAY_EJECT)) {
        log_path = RECOVERY_LOG_FILE;
        log_text("plugins: recovery boot (eject), skipping plugins\n");
        return;
    }
    if (tray_open()) {
        log_path = RECOVERY_LOG_FILE;
        log_text("plugins: tray open, skipping plugins\n");
        return;
    }
    if (delete_file(LOADING_FLAG)) {
        log_path = RECOVERY_LOG_FILE;
        log_text("plugins: previous boot died while loading plugins, skipping once\n");
        return;
    }

    struct { char names[MAX_PLUGINS][MAX_NAME]; void *files[MAX_PLUGINS]; Image images[MAX_PLUGINS]; } *found = ExAllocatePool_fn()(sizeof *found);
    if (!found) return;
    int count = list_plugins(found->names);
    log_value("plugins: found ", (u32)count);
    if (count) set_loading_flag();

    char path[sizeof PLUGIN_DIRECTORY + 1 + MAX_NAME] = PLUGIN_DIRECTORY "\\";
    // All files first: how much memory they need together
    u32 total = 0;
    for (int i = 0; i < count; i++) {
        copy(path + sizeof PLUGIN_DIRECTORY, found->names[i], length_of(found->names[i]) + 1);
        u32 size;
        found->files[i] = read_file(path, &size);
        if (found->files[i] && read_headers(&found->images[i], found->files[i], size)) {
            total += found->images[i].end - found->images[i].first;
            continue;
        }
        log_text("plugins: cannot load ");
        log_text(found->names[i]);
        log_text("\n");
        if (found->files[i]) ExFreePool_fn()(found->files[i]);
        found->files[i] = 0;
    }
    reserve_room(total);
    log_value("plugins: memory ", total);

    for (int i = 0; i < count; i++) {
        if (!found->files[i]) continue;
        log_text("plugins: loading ");
        log_text(found->names[i]);
        log_text("\n");
        write_log();
        copy(path + sizeof PLUGIN_DIRECTORY, found->names[i], length_of(found->names[i]) + 1);
        load_plugin(path, &found->images[i]);
        ExFreePool_fn()(found->files[i]);
    }
    free_rest_of_room();
    ExFreePool_fn()(found);
    if (count) delete_file(LOADING_FLAG);
    if (plugins) keep_code_segment_flat();
}

static void write_log(void)
{
    HANDLE file = log_buffer ? create_file(log_path, GENERIC_WRITE, 0, FILE_OVERWRITE_IF) : 0;
    if (!file) return;
    s64 offset = 0;
    IO_STATUS_BLOCK io;
    NtWriteFile_fn()(file, 0, 0, 0, &io, log_buffer, log_length, &offset);
    NtFlushBuffersFile_fn()(file, &io);
    NtClose_fn()(file);
}

static void load_all_plugins(void)
{
    log_buffer = ExAllocatePool_fn()(LOADER_LOG_BYTES);
    log_text("plugins: title start, Cerbios ");
    log_text(cerbios_build()->version);
    log_text("\n");
    scan_and_load();
    log_text("plugins: done\n");
    write_log();
    if (log_buffer) ExFreePool_fn()(log_buffer);
    log_buffer = 0;
}

static void title_start(void)
{
    load_all_plugins();

    u8 *site = (u8 *)cerbios_build()->title_start_call;
    u32 next = (u32)site + 5 + *(u32 *)(site + 1);
    if (next == (u32)title_start) next = cerbios_build()->title_start_setup;
    ((void (*)(void))next)();
}

// Cold boot, with the plugins already running: Cerbios sets the hard disk's
// UDMA mode, and before that the DVD drive's, by writing the drive's registers
// itself. It only raises the IRQL for that and does not look whether the disk
// driver has a request running: a plugin thread writing its log right then
// ended the boot with error 08, "No hard drive found". This stands in for that
// KfRaiseIrql: it returns with the disk idle and, at the raised IRQL, nobody
// left to start a new request.
#define DISPATCH_LEVEL 2
#define IDLE_WAIT_US 3000000  // a drive that never answers: go on, Cerbios reports it

static u8 __attribute__((fastcall)) raise_with_disk_idle(u8 irql)
{
    // IdexChannelObject (ordinal 357): its device queue at +0x24, Busy at +3 in that
    const volatile u8 *busy = (const volatile u8 *)kexport(357) + 0x27;
    void *thread = KeGetCurrentThread_fn()();
    // above every other thread: the running request ends in its DPC, and whoever waited for it cannot start the next
    s32 priority = KeSetPriorityThread_fn()(thread, 31);
    for (u32 waited = 0; *busy && waited < IDLE_WAIT_US; waited += 50) KeStallExecutionProcessor_fn()(50);
    u8 previous = KfRaiseIrql_fn()(DISPATCH_LEVEL);
    KeSetPriorityThread_fn()(thread, priority);
    KfRaiseIrql_fn()(irql);
    return previous;
}

// The kernel hands out contiguous memory (what the GPU needs) below 64 MB only,
// whatever is asked for, also on a 128 MB console. With this, a request whose
// lowest address is 64 MB or more, which could never be met, gets memory from
// there (plugins/highmem.h). Every other request is treated as before: titles
// whose D3D reaches only 64 MB (Halo) ask for memory "anywhere". The code goes
// into unused bytes of the kernel, so it needs nothing of ours when a quick
// reboot keeps the kernel's code.
static void allow_high_memory(const CERBIOS_BUILD *build)
{
    static const u8 stock[5] = { 0x3B, 0xF1, 0x89, 0x45, 0xF4 };  // cmp esi, ecx; mov [ebp-0Ch], eax
    u8 code[16] = {
        0xF6, 0xC4, 0x40,              // test ah, 40h: eax is the lowest page, 4000h is 64 MB
        0x74, 0x05,                    // jz +5
        0xB9, 0, 0, 0, 0,              // mov ecx, the last page a title may have
        0x89, 0x45, 0xF4, 0x3B, 0xF1,  // the two moved ones; the flags are the caller's next test
        0xC3,
    };
    u32 memory[9] = { sizeof memory };  // MM_STATISTICS: length, total pages, ...
    if (MmQueryStatistics_fn()(memory) < 0 || memory[1] <= 0x4000) return;
    u32 last = memory[1] - (0x4000 - 0x3FDF);  // the kernel's own margin
    copy(code + 6, &last, 4);
    u8 *site = (u8 *)build->contiguous_limit, *gap = (u8 *)build->text_gap;
    for (u32 i = 0; i < sizeof stock; i++)
        if (site[i] != stock[i]) return;  // done before a quick reboot, or not the code we know
    for (u32 i = 0; i < sizeof code; i++)
        if (gap[i]) return;
    patch_bytes(gap, code, sizeof code);
    u8 call[5] = { 0xE8 };
    u32 displacement = (u32)gap - ((u32)site + 5);
    copy(call + 1, &displacement, 4);
    patch_bytes(site, call, sizeof call);
}

void NTAPI ModuleEntry(void *base)
{
    (void)base;
    const CERBIOS_BUILD *build = cerbios_build();
    if (!build) return;  // an unknown Cerbios: load nothing, touch nothing
    // Gap word 0 survives a quick reboot, but what it points to (a plugin's
    // memory) does not: clear it before anything can use it (crashlog).
    static const u32 zero = 0;
    patch_bytes((void *)build->gap, &zero, sizeof zero);
    allow_high_memory(build);
    u8 *site = (u8 *)build->title_start_call;
    if (*site == 0xE8 && (u32)site + 5 + *(u32 *)(site + 1) == build->title_start_setup)
        patch_branch(site, (void *)title_start);
    for (int i = 0; i < 2; i++) {
        site = (u8 *)build->disk_setup_raise[i];
        // INIT code: a quick reboot (every game launch) comes here with those pages gone, and does not run it
        if (MmIsAddressValid_fn()(site) && MmIsAddressValid_fn()(site + 4) && *site == 0xE8 &&
            (u32)site + 5 + *(u32 *)(site + 1) == (u32)KfRaiseIrql_fn())
            patch_branch(site, (void *)raise_with_disk_idle);
    }
}
