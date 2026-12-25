// dash.c: netiso in UIX Lite's dashboard. Adds two functions to the
// dashboard's script object theConfig, for the Launcher's network category
// (apps/uixlite/patch_xap.py):
//
//     theConfig.NetIsoList()       string: the server's images, "a|b|c" ("" if none answered)
//                                  (returns at once: a low-priority thread asks the server
//                                  when the dashboard starts and again after each call)
//     theConfig.NetIsoMount(name)  int: mounts the image and quick-reboots into it; 0 if the mount failed
//
// How: the dashboard asks for theConfig's function table through a function
// at 0x3a490; UIX Lite already turned it into a jump to its own table builder
// (0x1fe430), which copies the retail table and appends UIX's functions. At
// title start, once the dashboard's XBE is loaded (titlehook.h), the jump is
// pointed here instead: this calls UIX's builder, copies its table and
// appends netiso's two entries. Entries are copied from existing ones with
// the same signature, so only code and name change.
//
// Only for UIX Lite 0.6.261204: every address used is checked for the bytes
// that build has, and any other dashboard is left alone. Nothing on disk
// changes.
#include "dash.h"
#include "../cerbios.h"
#include "../titlehook.h"
#include "log.h"

typedef unsigned short wchar;

// theConfig's table: a member pointer (code and 3 adjustors), the signature, the name.
typedef struct {
    ULONG code, adjust[3];
    unsigned short signature, pad;
    const wchar *name;
} ScriptFn;

#define SIGNATURE_STRING 8      // string f(), like GetXdashVersion
#define SIGNATURE_INT_STRING 25  // int f(string), like NtFileExists
#define MAX_FUNCTIONS 256

// UIX Lite 0.6.261204 (xboxdash.xbe, SHA-256 FC05B595...)
#define FUNCTION_MAP 0x0003A490u      // jmp UIX's builder
#define UIX_FUNCTION_MAP 0x001FE430u  // cmp byte [built], 0; jnz return_table
#define OP_NEW 0x00072B2Fu            // retail operator new (cdecl)
#define STRING_CTOR 0x00032090u       // retail CStrObject(const wchar *, object) (thiscall, ret 4)
#define STRING_SIZE 0x20

static const struct {
    ULONG address;
    unsigned char length, bytes[13];
} pins[] = {
    { FUNCTION_MAP, 5, { 0xE9, 0x9B, 0x3F, 0x1C, 0x00 } },
    { UIX_FUNCTION_MAP, 13, { 0x80, 0x3D, 0xD4, 0xD2, 0x20, 0x00, 0x00, 0x0F, 0x85, 0x59, 0x09, 0x00, 0x00 } },
    { 0x001FED96u, 6, { 0xB8, 0xD8, 0xD2, 0x20, 0x00, 0xC3 } },  // the builder's return: mov eax, table; ret
    { OP_NEW, 12, { 0x6A, 0x01, 0xFF, 0x74, 0x24, 0x08, 0xE8, 0x5A, 0x16, 0x00, 0x00, 0x59 } },
    { STRING_CTOR, 12, { 0x6A, 0xFF, 0x64, 0xA1, 0x00, 0x00, 0x00, 0x00, 0x68, 0x78, 0x93, 0x0C } },
};

static const PLUGIN_INFO *plugin;
static ScriptFn *(*uix_function_map)(void);
static bool built;

// The list, kept by the lister thread. Asking the server takes ~1 s of
// polling; the dashboard's own thread must not wait for it.
#define LIST_SIZE 8192   // ~200 images with their titles
#define MAX_IMAGES 256
#define LINK_POLL 5
#define XNET_SETTINGS_SIZE 0x1EC
// Allocated only when the title is the dashboard: a game keeps the memory.
static struct {
    unsigned char listed[LIST_SIZE];  // netiso_names' format, guarded by list_lock
    unsigned char fresh[LIST_SIZE];   // the lister's
    unsigned char names[LIST_SIZE];   // NetIsoList's
    wchar text[LIST_SIZE];
    const unsigned char *entries[MAX_IMAGES];
    ScriptFn table[MAX_FUNCTIONS];
    __attribute__((aligned(4))) unsigned char settings[XNET_SETTINGS_SIZE];  // restart_dash_network
} *dash;
static bool have_list;
static KEVENT list_lock, list_wanted, list_ready;

// The dashboard's network stack (XNet) sets its interface up once, when it
// starts, and without a link then it asks for no address, ever: 0.0.0.0 and a
// red X until the next title. When the link came later its own setup is run
// again: the saved settings loaded, then the interface configured from them
// (it cleans up what was there first, and raises the IRQL itself).
#define XNET_INTERFACE (*(unsigned char *volatile *)0x00179DF0)
#define XNET_BUSY ((volatile LONG *)0x00179DEC)  // 1 while the stack is being started or stopped
#define XNET_LOAD 0x00130EC4u                    // BOOL __stdcall (settings)
#define XNET_CONFIGURE 0x0013B554u               // int __thiscall (interface, settings, 0)
#define XNET_STATE 0xA78                         // in the interface; 0x10: set up without a link

static void restart_dash_network(void)
{
    static const unsigned char load[] = { 0x55, 0x8B, 0xEC, 0x51, 0x51, 0xA1, 0xF0, 0x9D, 0x17, 0x00 };
    static const unsigned char configure[] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x24, 0x53, 0x56, 0x57, 0x8B, 0xD9 };
    for (ULONG i = 0; i < sizeof load; i++)
        if (((const unsigned char *)XNET_LOAD)[i] != load[i]) return;
    for (ULONG i = 0; i < sizeof configure; i++)
        if (((const unsigned char *)XNET_CONFIGURE)[i] != configure[i]) return;

    LARGE_INTEGER moment = { .QuadPart = -10000LL * 50 };
    for (int i = 0; InterlockedCompareExchange(XNET_BUSY, 1, 0); i++) {
        if (i == 100) return;
        KeDelayExecutionThread(KernelMode, FALSE, &moment);
    }
    unsigned char *interface = XNET_INTERFACE;
    if (interface && *(volatile ULONG *)(interface + XNET_STATE) & 0x10) {
        ((BOOL(__attribute__((stdcall)) *)(void *))XNET_LOAD)(dash->settings);
        int result = ((int(__attribute__((thiscall)) *)(void *, void *, ULONG))XNET_CONFIGURE)(interface, dash->settings, 0);
        note("the link came late: the dashboard's network set up again (%u)", (ULONG)result);
    }
    *XNET_BUSY = 0;
}

static VOID NTAPI lister(PVOID context)
{
    (void)context;
    unsigned char *fresh = dash->fresh;
    KeSetPriorityThread(KeGetCurrentThread(), 1);  // below the dashboard: its frames keep coming
    // No link at the start (a network bridge can take longer to boot than the Xbox): looked for
    // every LINK_POLL seconds, the first time once the dashboard has started its own network.
    while (have_list) {
        LARGE_INTEGER interval = { .QuadPart = -10000000LL * LINK_POLL };
        KeDelayExecutionThread(KernelMode, FALSE, &interval);
        KeSetPriorityThread(KeGetCurrentThread(), 15);  // not preempted in the PHY (netiso.c, link_there)
        bool up = netiso_start_network();
        KeSetPriorityThread(KeGetCurrentThread(), 1);
        if (!up) continue;
        restart_dash_network();
        break;
    }
    for (;;) {
        netiso_names(fresh, LIST_SIZE, LIST_TITLES);
        KeWaitForSingleObject(&list_lock, Executive, KernelMode, FALSE, NULL);
        // An empty answer (the server missed this round, or the link blinked)
        // keeps the list there is: the Launcher's list went blank for one visit.
        if (fresh[0] || !have_list)
            for (ULONG i = 0; i < LIST_SIZE; i++) dash->listed[i] = fresh[i];
        have_list = true;
        KeSetEvent(&list_lock, 0, FALSE);
        KeSetEvent(&list_ready, 0, FALSE);
        KeWaitForSingleObject(&list_wanted, Executive, KernelMode, FALSE, NULL);
    }
}

static void start_lister(bool link)
{
    KeInitializeEvent(&list_lock, SynchronizationEvent, TRUE);
    KeInitializeEvent(&list_wanted, SynchronizationEvent, FALSE);
    KeInitializeEvent(&list_ready, NotificationEvent, FALSE);
    have_list = !link;  // without a link: an empty one, nobody waits for it
    HANDLE thread;
    if (NT_SUCCESS(PsCreateSystemThread(&thread, NULL, lister, NULL, FALSE))) NtClose(thread);
}

static const wchar name_list[] = u"NetIsoList";
static const wchar name_mount[] = u"NetIsoMount";

static void *make_string(const wchar *text)
{
    void *object = ((void *(*)(ULONG))OP_NEW)(STRING_SIZE);
    if (!object) return NULL;
    return ((void *(__attribute__((thiscall)) *)(const wchar *, void *))STRING_CTOR)(text, object);
}

// Appends UTF-8 bytes [from, to) as UTF-16 (BMP only; anything else becomes '?').
static ULONG put_utf8(wchar *text, ULONG length, ULONG room, const unsigned char *from, const unsigned char *to)
{
    while (from < to && length < room) {
        ULONG c = *from++, more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (more) c &= 0x3F >> more;
        else if (c >= 0x80) c = '?';
        for (; more && from < to && (*from & 0xC0) == 0x80; more--) c = c << 6 | (*from++ & 0x3F);
        text[length++] = more || c > 0xFFFF ? '?' : (wchar)c;
    }
    return length;
}

// The part before ';' (the title), or 0 when the entry has none.
static ULONG title_length(const unsigned char *entry)
{
    for (ULONG i = 0; entry[i]; i++)
        if (entry[i] == ';') return i;
    return 0;
}

static __attribute__((thiscall)) void *NetIsoList(void *self)
{
    (void)self;
    unsigned char *names = dash->names;
    wchar *text = dash->text;
    // Entered before the first answer (just after the dashboard started): wait for it, at most 2 s.
    LARGE_INTEGER limit = { .QuadPart = -20000000LL };
    if (!have_list) KeWaitForSingleObject(&list_ready, Executive, KernelMode, FALSE, &limit);
    KeWaitForSingleObject(&list_lock, Executive, KernelMode, FALSE, NULL);
    for (ULONG i = 0; i < LIST_SIZE; i++) names[i] = dash->listed[i];
    ULONG used = have_list ? LIST_SIZE : 0, length = 0;
    KeSetEvent(&list_lock, 0, FALSE);
    KeSetEvent(&list_wanted, 0, FALSE);  // fresh for the next visit
    // "a\0T;b\0\0" -> "a|T;b"; the script shows the part before ';'. Two
    // images of one game show as "T (file)".
    const unsigned char **entries = dash->entries;
    ULONG count = 0;
    for (ULONG i = 0; i + 1 < used && names[i] && count < MAX_IMAGES; i++) {
        entries[count++] = names + i;
        while (names[i]) i++;
    }
    const ULONG room = LIST_SIZE - 1;
    for (ULONG e = 0; e < count; e++) {
        const unsigned char *entry = entries[e];
        ULONG title = title_length(entry), end = title;
        while (entry[end]) end++;
        bool twin = false;
        for (ULONG o = 0; title && o < count && !twin; o++) {
            if (o == e || title_length(entries[o]) != title) continue;
            twin = true;
            for (ULONG k = 0; k < title && twin; k++) twin = entries[o][k] == entry[k];
        }
        if (e && length < room) text[length++] = '|';
        if (twin) {
            length = put_utf8(text, length, room, entry, entry + title);
            length = put_utf8(text, length, room, (const unsigned char *)" (", (const unsigned char *)" (" + 2);
            length = put_utf8(text, length, room, entry + title + 1, entry + end);
            length = put_utf8(text, length, room, (const unsigned char *)")", (const unsigned char *)")" + 1);
            length = put_utf8(text, length, room, entry + title, entry + end);
        } else {
            length = put_utf8(text, length, room, entry, entry + end);
        }
    }
    text[length] = 0;
    return make_string(text);
}

static __attribute__((thiscall)) int NetIsoMount(void *self, const wchar *name)
{
    (void)self;
    char ascii[256];
    ULONG length = 0;
    while (name && name[length] && length < sizeof ascii - 1) {
        ascii[length] = (char)name[length];
        length++;
    }
    ascii[length] = 0;
    if (!NT_SUCCESS(netiso_mount(ascii))) return 0;
    HalReturnToFirmware(HalQuickRebootRoutine);  // the game boots from the mount
    return 1;
}

static const ScriptFn *with_signature(const ScriptFn *from, unsigned short signature)
{
    for (; from->code; from++)
        if (from->signature == signature) return from;
    return NULL;
}

static void add(ULONG *count, const ScriptFn *like, void *code, const wchar *name)
{
    if (!like || *count >= MAX_FUNCTIONS - 1) return;
    dash->table[*count] = *like;
    dash->table[*count].code = (ULONG)code;
    dash->table[*count].name = name;
    (*count)++;
}

// In place of the dashboard's function at 0x3a490: no arguments, returns the table.
static ScriptFn *function_map(void)
{
    ScriptFn *uix = uix_function_map();
    if (built) return dash->table;
    ULONG count = 0;
    for (const ScriptFn *f = uix; f->code && count < MAX_FUNCTIONS - 3; f++) dash->table[count++] = *f;
    add(&count, with_signature(uix, SIGNATURE_STRING), (void *)NetIsoList, name_list);
    add(&count, with_signature(uix, SIGNATURE_INT_STRING), (void *)NetIsoMount, name_mount);
    dash->table[count].code = 0;
    built = true;
    return dash->table;
}

static bool pinned(void)
{
    for (ULONG i = 0; i < sizeof pins / sizeof pins[0]; i++) {
        const unsigned char *memory = (const unsigned char *)pins[i].address;
        if (!MmIsAddressValid((PVOID)pins[i].address) || !MmIsAddressValid((PVOID)(pins[i].address + pins[i].length - 1)))
            return false;
        for (ULONG k = 0; k < pins[i].length; k++)
            if (memory[k] != pins[i].bytes[k]) return false;
    }
    return true;
}

static void title_loaded(void)
{
    if (CerbiosTitleId != CERBIOS_DASHBOARD_TITLE_ID) return;
    if (!pinned()) {
        note("dashboard is not UIX Lite 0.6.261204: no network launcher functions");
        return;
    }
    if (!dash && !(dash = ExAllocatePool(sizeof *dash))) {
        note("no memory for the network launcher's list");
        return;
    }
    for (ULONG i = 0; i < sizeof *dash; i++) ((unsigned char *)dash)[i] = 0;
    built = false;
    start_lister(netiso_start_network());
    uix_function_map = (ScriptFn * (*)(void)) plugin->patch_branch((void *)FUNCTION_MAP, (void *)function_map);
    note("UIX Lite 0.6.261204: NetIsoList and NetIsoMount added to theConfig");
}

void dash_install(const PLUGIN_INFO *info)
{
    plugin = info;
    if (!titlehook_install(info, title_loaded)) note("unknown Cerbios build: no dashboard functions");
}
