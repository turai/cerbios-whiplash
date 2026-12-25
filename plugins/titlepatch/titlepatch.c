#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"
#include "../cerbios.h"
#include "../titlehook.h"

#define PATCH_FILE "\\Device\\Harddisk0\\Partition1\\Cerbios\\titlepatches.txt"
#define XBE_BASE 0x00010000u
#define MAX_BYTES 64
#define MAX_PATCHES 512
#define MAX_FILE (1 << 20)

typedef struct {
    ULONG title;
    ULONG address;
    bool file_offset;
    unsigned char length;
    unsigned char original[MAX_BYTES];
    unsigned char replacement[MAX_BYTES];
} Patch;

static Patch *patches;
static ULONG patch_count;

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c |= 0x20;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static bool is_blank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == ','; }
static bool is_comment(char c) { return !c || c == '#' || c == ';'; }

static ULONG parse_hex(const char *s, ULONG *value)
{
    ULONG at = 0, digits = 0;
    *value = 0;
    if (s[0] == '0' && (s[1] | 0x20) == 'x') at = 2;
    for (; hex_digit(s[at]) >= 0; at++, digits++) *value = *value << 4 | hex_digit(s[at]);
    return digits && digits <= 8 ? at : 0;
}

static const char *skip_blanks(const char *s)
{
    while (is_blank(*s)) s++;
    return s;
}

static bool parse_line(const char *s, Patch *patch)
{
    ULONG used;
    unsigned char bytes[MAX_BYTES * 2];
    ULONG count = 0, split = 0;

    s = skip_blanks(s);
    if (!(used = parse_hex(s, &patch->title))) return false;
    s = skip_blanks(s + used);

    patch->file_offset = (*s | 0x20) == 'f';
    if (patch->file_offset) s++;
    if (!(used = parse_hex(s, &patch->address))) return false;
    s += used;

    for (s = skip_blanks(s); !is_comment(*s); s = skip_blanks(s)) {
        if (*s == ':' || *s == '|') {
            if (split) return false;
            split = count;
            s++;
            continue;
        }
        if (hex_digit(s[0]) < 0 || hex_digit(s[1]) < 0 || count >= sizeof bytes) return false;
        bytes[count++] = (unsigned char)(hex_digit(s[0]) << 4 | hex_digit(s[1]));
        s += 2;
    }

    if (!split) {
        if (count & 1) return false;
        split = count / 2;
    }
    if (!split || split > MAX_BYTES || count - split != split) return false;

    patch->length = (unsigned char)split;
    for (ULONG i = 0; i < split; i++) {
        patch->original[i] = bytes[i];
        patch->replacement[i] = bytes[split + i];
    }
    return true;
}

static void add_line(const char *line)
{
    const char *start = skip_blanks(line);
    if (is_comment(*start)) return;

    Patch patch;
    if (!parse_line(line, &patch)) {
        DbgPrint("titlepatch: bad line: %s\n", line);
        return;
    }
    if (patch_count < MAX_PATCHES) patches[patch_count++] = patch;
}

static void load_patch_file(void)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE file;
    union { FILE_NETWORK_OPEN_INFORMATION fields; unsigned char bytes[0x38]; } info;
    RtlInitAnsiString(&name, PATCH_FILE);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(NtOpenFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io, FILE_SHARE_READ,
                               FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
        return;

    char *text = NULL;
    LONGLONG size = 0;
    if (NT_SUCCESS(NtQueryInformationFile(file, &io, &info, sizeof info, FileNetworkOpenInformation)))
        size = info.fields.EndOfFile.QuadPart;

    if (size > 0 && size < MAX_FILE && (text = ExAllocatePool((ULONG)size + 1))) {
        LARGE_INTEGER offset = { .QuadPart = 0 };
        if (NT_SUCCESS(NtReadFile(file, NULL, NULL, NULL, &io, text, (ULONG)size, &offset))) {
            text[io.Information] = 0;
            for (char *line = text, *end; *line; line = end) {
                for (end = line; *end && *end != '\n'; end++) ;
                if (*end) *end++ = 0;
                add_line(line);
            }
        }
        ExFreePool(text);
    }
    NtClose(file);
}

static ULONG file_offset_to_address(ULONG offset)
{
    const unsigned char *xbe = (const unsigned char *)XBE_BASE;
    ULONG sections = *(const ULONG *)(xbe + 0x11C);
    const unsigned char *header = (const unsigned char *)*(const ULONG *)(xbe + 0x120);
    if (sections > 256 || !MmIsAddressValid((PVOID)header)) return 0;

    for (ULONG i = 0; i < sections; i++, header += 0x38) {
        ULONG address = *(const ULONG *)(header + 4);
        ULONG raw = *(const ULONG *)(header + 0xC), raw_size = *(const ULONG *)(header + 0x10);
        if (offset >= raw && offset < raw + raw_size) return address + (offset - raw);
    }
    return 0;
}

static bool is_mapped(ULONG address, ULONG length)
{
    for (ULONG page = address & ~0xFFFu; page < address + length; page += 0x1000)
        if (!MmIsAddressValid((PVOID)page)) return false;
    return true;
}

static bool bytes_match(const unsigned char *memory, const unsigned char *expected, ULONG length)
{
    for (ULONG i = 0; i < length; i++)
        if (memory[i] != expected[i]) return false;
    return true;
}

// An XBE section without the writable flag (most games' .text) is mapped
// read-only, and a plain write to it faults (Batman Begins: bugcheck 0x1E
// writing its code). So the bytes go in with write protection lifted, with
// interrupts off so nothing else runs while it is, as a debugger would.
static void write_code(unsigned char *destination, const unsigned char *source, ULONG length)
{
    ULONG flags, cr0;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags));
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0 & ~0x10000u));
    for (ULONG k = 0; k < length; k++) ((volatile unsigned char *)destination)[k] = source[k];
    __asm__ volatile("mov %0, %%cr0" ::"r"(cr0) : "memory");
    __asm__ volatile("push %0; popf" ::"r"(flags) : "cc", "memory");
}

static void apply_patches(void)
{
    ULONG title = CerbiosTitleId, applied = 0, skipped = 0;

    for (ULONG i = 0; i < patch_count; i++) {
        const Patch *patch = &patches[i];
        if (patch->title != title) continue;

        ULONG address = patch->file_offset ? file_offset_to_address(patch->address) : patch->address;
        if (!address || !is_mapped(address, patch->length)) {
            DbgPrint("titlepatch: %08x %s%x not loaded, skipped\n", title, patch->file_offset ? "f" : "", patch->address);
            skipped++;
            continue;
        }

        unsigned char *memory = (unsigned char *)address;
        if (bytes_match(memory, patch->replacement, patch->length) && !bytes_match(memory, patch->original, patch->length))
            continue;
        if (!bytes_match(memory, patch->original, patch->length)) {
            DbgPrint("titlepatch: %08x %x original bytes differ, skipped\n", title, address);
            skipped++;
            continue;
        }

        write_code(memory, patch->replacement, patch->length);
        applied++;
    }

    if (applied || skipped)
        DbgPrint("titlepatch: title %08x: %lu applied, %lu skipped\n", title, applied, skipped);

    // Plugins load again for the next title: the list (70 KB) is not needed any more.
    ExFreePool(patches);
    patches = NULL;
    patch_count = 0;
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION || !cerbios_supported()) return STATUS_UNSUCCESSFUL;

    patches = ExAllocatePool(sizeof(Patch) * MAX_PATCHES);
    if (!patches) return STATUS_NO_MEMORY;
    load_patch_file();
    DbgPrint("titlepatch: %lu patches loaded\n", patch_count);
    if (!patch_count) {
        ExFreePool(patches);
        return STATUS_UNSUCCESSFUL;
    }

    // After the XBE is loaded, before its entry point (Cerbios' own list runs first).
    if (!titlehook_install(info, apply_patches)) {
        DbgPrint("titlepatch: unknown Cerbios build, not hooking\n");
        ExFreePool(patches);
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}
