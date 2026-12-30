// browse.c: the FILES tab (folders and games on the hard disk, and the disc)
// and the NETWORK tab (netiso's images). A starts a game.
//
// Lists roll: only a window of WINDOW entries is in memory, however many a
// folder has. FATX gives entries in no order and cannot start at the nth, so
// a window is made by one pass over the folder that keeps the entries next to
// a given one in the sorted order (gather). The server's list is the same,
// passed over in the text it sent.
//
// Above the names in NETWORK: the pinned games (X), then the last ones
// started. In FILES, the last ones started are above the drives.
#include "overlay.h"
#include "../ini.h"

#define WINDOW OVERLAY_ROWS
#define STEP (WINDOW / 2)  // entries a window rolls by
#define MARGIN 8           // rolled when the cursor is this near its end (a screen of rows)
#define FATX_NAME 42
#define NAME_MOST 232  // characters, on a USB drive: LAUNCH_IMAGE_PATH less "\Device\Harddisk0\Partition1\"
#define SHOWN 64
#define PATH 300
#define LONG_NAME 22  // characters that fit on a row, about

#define NETISO_DEVICE "\\Device\\NetIso0"
#define IOCTL_NETISO_LIST 0x4E490001u    // names (every netiso.dll)
#define IOCTL_NETISO_TITLES 0x4E490002u  // "<title id, 8 hex><title>;<name>", or "00000000<name>"
#define LIST_BYTES (64 * 1024)  // less when memory is short:
#define LIST_LEAST (16 * 1024)
#define LIST_SPARE_KB 48        // left for the thread that asks, and the menu

#define SMC_ADDRESS 0x20
#define SMC_TRAY 0x03

enum { FOLDER, DRIVE, BUSY /* a drive not mounted yet */, DISC, PROGRAM, ISO, CCI, NETWORK };

typedef struct Item {
    const char *text;  // the name in the server's list, or a recent file's path; NULL: it is own
    u32 id;            // the game's title id, 0: none of its own
    char own[NAME_MOST + 1];
    u8 kind;
    u8 top;       // above the names: PINNED, RECENT and up (newest first); 0: in its place
    bool pinned;
} Item;
enum { PINNED = 1, RECENT };
#define RECENTS 3

typedef struct Browser {
    Item items[WINDOW], spare[WINDOW];
    u32 count, cursor;
    bool before, after;   // entries beyond the window
    bool confirm;         // A was pressed once on the cursor's game
    const char *problem;  // the hint, until the cursor moves
    const char *empty;    // the only row when there are no entries
    u32 passed, drives;   // the drives: how many were passed, and which there were, when they were listed
    char shown[WINDOW][SHOWN], hint[160];
    char recent[RECENTS][PATH];  // FILES: the paths
} Browser;

static Browser *files, *network;  // while the overlay is open, once shown

// Where FILES is, kept for the next open: a folder without the last '\\', or
// "" for the drives; its partition is the first volume_length characters.
static char place[PATH];
static u32 volume_length;
static Item last;  // the entry the cursor was on
static bool have_last;

// The server's list; the thread asking for it may outlive the overlay's view.
typedef struct NetList {
    volatile LONG users;
    volatile bool ready;
    bool ids;  // each entry starts with its title id
    u32 room;  // of text
    char text[];
} NetList;
static NetList *list;
static volatile PKTHREAD asking;

// --- text ---------------------------------------------------------------------

static u32 length_of(const char *s)
{
    u32 n = 0;
    while (s[n]) n++;
    return n;
}

static void append(char *to, u32 room, const char *s)
{
    u32 n = length_of(to);
    while (*s && n + 1 < room) to[n++] = *s++;
    to[n] = 0;
}

static void set(char *to, u32 room, const char *s)
{
    to[0] = 0;
    append(to, room, s);
}

// Up to n bytes of UTF-8 as the menu's text (Windows-1252; else '?').
static void put_utf8(char *to, u32 room, const char *from, u32 n)
{
    u32 out = 0;
    for (u32 i = 0; i < n && out + 1 < room;) {
        u32 c = (u8)from[i++];
        if (c >= 0x80) {
            c &= c >= 0xF0 ? 0x07 : c >= 0xE0 ? 0x0F : 0x1F;
            while (i < n && ((u8)from[i] & 0xC0) == 0x80) c = c << 6 | (from[i++] & 0x3F);
            for (u32 k = 0; k < 32; k++)
                if (font_1252[k] == c) c = 0x80 + k;
            if (c > 0xFF) c = '?';
        }
        to[out++] = (char)c;
    }
    to[out] = 0;
}

// "[A] start" and more below a file's name: its middle is left out if it is long.
#define HINT_NAME 30
static void put_short(char *to, u32 room, const char *name)
{
    char text[SHOWN * 4];
    u32 n = length_of(name);
    put_utf8(text, sizeof text, name, n);
    n = length_of(text);
    if (n > HINT_NAME) {
        u32 half = (HINT_NAME - 3) / 2;
        for (u32 i = 0; i < 3; i++) text[half + i] = '.';
        for (u32 i = 0; i <= half; i++) text[half + 3 + i] = text[n - half + i];
    }
    append(to, room, text);
}

static u8 lower(char c) { return c >= 'A' && c <= 'Z' ? c + 32 : (u8)c; }

static bool ends_with(const char *s, const char *end)
{
    u32 n = length_of(s), e = length_of(end);
    if (n <= e) return false;
    for (u32 i = 0; i < e; i++)
        if (lower(s[n - e + i]) != end[i]) return false;
    return true;
}

static const char *name_of(const Item *item) { return item->text ? item->text : item->own; }

// The list's order: what is above the names, folders, then by name in any case.
static int order(const Item *a, const Item *b)
{
    if (a->top != b->top) return (u8)(a->top - 1) < (u8)(b->top - 1) ? -1 : 1;  // 0 last
    if ((a->kind == FOLDER) != (b->kind == FOLDER)) return a->kind == FOLDER ? -1 : 1;
    const char *p = name_of(a), *q = name_of(b);
    for (u32 i = 0;; i++) {
        if (lower(p[i]) != lower(q[i])) return lower(p[i]) < lower(q[i]) ? -1 : 1;
        if (!p[i]) break;
    }
    for (u32 i = 0;; i++) {  // a server's names can differ in case only
        if (p[i] != q[i]) return p[i] < q[i] ? -1 : 1;
        if (!p[i]) return 0;
    }
}

// --- pinned and recent games ------------------------------------------------------

// Kept in plugins.ini, each a list "a,b,c": a pinned game by its title id (it
// is found again when its file has another name, or on another server) or else
// its file name; the last ones started, newest first, by file name or path.
#define KEY_PINS "NETISO_PINS"
#define KEY_NETWORK_RECENT "NETISO_RECENT"
#define KEY_FILES_RECENT "OVERLAY_RECENT"
#define GAMES 1024  // characters of a list: about 110 title ids
static char pins[GAMES], network_recent[GAMES], files_recent[GAMES];
static bool lists_read;  // else they are not written either: what is there would be lost

static int hex_digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : lower(c) >= 'a' && lower(c) <= 'f' ? lower(c) - 'a' + 10 : -1;
}

static u32 hex(const char *s, u32 digits)
{
    u32 v = 0;
    while (digits-- && hex_digit(*s) >= 0) v = v << 4 | (u32)hex_digit(*s++);
    return v;
}

// A title id that names one game: not 0, nor those homebrew and dashboards share.
static u32 own_id(u32 id) { return id >> 16 == 0 || id >> 16 >= 0xFFFE ? 0 : id; }

// Names in a list have these as %XX: the ini's comments, and its spaces.
static bool plain(char c) { return (u8)c > ' ' && c != ',' && c != ';' && c != '#' && c != '%'; }

static const char *next_game(const char *entry)
{
    while (*entry && *entry != ',') entry++;
    return *entry ? entry + 1 : entry;
}

static bool is_game(const char *entry, const char *name, u32 id)
{
    u32 n = 0;
    while (hex_digit(entry[n]) >= 0) n++;
    if (id && n == 8 && (!entry[n] || entry[n] == ',') && hex(entry, 8) == id) return true;
    for (; *entry && *entry != ','; entry++, name++) {
        char c = *entry;
        if (c == '%' && hex_digit(entry[1]) >= 0 && hex_digit(entry[2]) >= 0) c = (char)hex(entry + 1, 2), entry += 2;
        if (c != *name) return false;
    }
    return !*name;
}

// The game's place in a list, or -1.
static int game_in(const char *games, const char *name, u32 id)
{
    int i = 0;
    for (const char *e = games; *e; e = next_game(e), i++)
        if (is_game(e, name, id)) return i;
    return -1;
}

static bool nth_game(const char *games, u32 n, char *name)  // PATH characters
{
    while (n-- && *games) games = next_game(games);
    u32 out = 0;
    for (; *games && *games != ',' && out + 1 < PATH; games++) {
        char c = *games;
        if (c == '%' && hex_digit(games[1]) >= 0 && hex_digit(games[2]) >= 0) c = (char)hex(games + 1, 2), games += 2;
        name[out++] = c;
    }
    name[out] = 0;
    return out != 0;
}

static void drop_game(char *games, const char *name, u32 id)
{
    for (char *e = games; *e;) {
        const char *next = next_game(e);
        if (!is_game(e, name, id)) {
            e += next - e;
            continue;
        }
        for (char *to = e; (*to = *next); to++) next++;
    }
    u32 n = length_of(games);
    if (n && games[n - 1] == ',') games[n - 1] = 0;
}

static void keep_games(char *games, u32 n)
{
    char *e = games;
    while (n-- && *e) e += next_game(e) - e;
    if (*e) e[e > games ? -1 : 0] = 0;
}

// Puts a game first; false: no room.
static bool add_game(char *games, const char *name, u32 id)
{
    u32 size = 0, n = length_of(games);
    if (id) size = 8;
    else for (const char *s = name; *s; s++) size += plain(*s) ? 1 : 3;
    if (n + size + 2 > GAMES) return false;
    if (n) {
        for (u32 i = n + 1; i--;) games[size + 1 + i] = games[i];
        games[size] = ',';
    } else {
        games[size] = 0;
    }
    static const char digits[] = "0123456789ABCDEF";
    if (id) {
        for (u32 i = 0; i < 8; i++) games[i] = digits[id >> (28 - 4 * i) & 15];
        return true;
    }
    for (; *name; name++) {
        if (plain(*name)) *games++ = *name;
        else *games++ = '%', *games++ = digits[(u8)*name >> 4], *games++ = digits[*name & 15];
    }
    return true;
}

static bool save_games(const char *key, const char *games)
{
    INI_SETTING setting = { key, games };
    return ini_save(&setting, 1);
}

static void read_games(char *games, const char *value)
{
    u32 n = 0;
    for (; value && *value && *value != '\n' && *value != ';' && *value != '#'; value++) {
        if ((u8)*value <= ' ') continue;
        if (n == GAMES - 1) {  // too long: its last, cut, is left out
            while (n && games[n] != ',') n--;
            break;
        }
        games[n++] = *value;
    }
    games[n] = 0;
}

void browse_init(const char *ini)
{
    if (!ini) return;
    read_games(pins, ini_value(ini, KEY_PINS));
    read_games(network_recent, ini_value(ini, KEY_NETWORK_RECENT));
    read_games(files_recent, ini_value(ini, KEY_FILES_RECENT));
    lists_read = true;
}

// An image's file name, after its title.
static const char *image_file(const Item *item)
{
    for (const char *s = item->text; *s; s++)
        if (*s == ';') return s + 1;
    return item->text;
}

// --- a window -------------------------------------------------------------------

// The letter an entry is found under, equal ones next to each other in the
// list; its low byte is what is shown.
static u32 letter_of(const Item *item)
{
    if (item->top) return '*';
    u8 c = lower(*name_of(item));
    u32 letter = c < 'a' ? 0x100 | '#' : c > 'z' ? 0x200 | '#' : 0x100 | (c - 32);
    return item->kind == FOLDER ? letter : 0x400 | letter;
}

// Keeps, sorted, the n entries next to key: after it (way 1) or before it
// (way -1, nearest first); key itself too if asked. No key: the first ones.
typedef struct Gather {
    const Item *key;
    int way;
    bool with_key;
    Item *out;
    u32 n, kept, total;
    u32 only, skip;  // letters (letter_of), 0: any
} Gather;

static void visit(Gather *g, const Item *item)
{
    if (g->only && letter_of(item) != g->only) return;
    if (g->skip && letter_of(item) == g->skip) return;
    if (g->key) {
        int o = order(item, g->key) * g->way;
        if (o < 0 || (o == 0 && !g->with_key)) return;
    }
    g->total++;
    u32 at = g->kept;
    while (at && order(item, &g->out[at - 1]) * g->way < 0) at--;
    if (at == g->n) return;
    if (g->kept < g->n) g->kept++;
    for (u32 i = g->kept - 1; i > at; i--) g->out[i] = g->out[i - 1];
    g->out[at] = *item;
}

// The other part of a split image, "Game.1.iso" and "Game.2.iso", in the folder
// at folder: its path if name is part `digit` and that file is there.
static bool other_part(const char *folder, const char *name, char digit, char *path)
{
    u32 n = length_of(name);
    if (n < 7 || name[n - 6] != '.' || name[n - 5] != digit) return false;
    set(path, PATH, folder), append(path, PATH, "\\"), append(path, PATH, name);
    path[length_of(path) - 5] = digit == '1' ? '2' : '1';
    return file_exists(path);
}

static bool walk_folder(Gather *g)
{
    char path[PATH];
    set(path, PATH, place);
    if (!path[volume_length]) append(path, PATH, "\\");  // a partition's root
    HANDLE dir = dir_open(path);
    if (!dir) return false;
    union {
        FILE_DIRECTORY_INFORMATION info;
        u8 bytes[sizeof(FILE_DIRECTORY_INFORMATION) + 256];
    } entry;
    IO_STATUS_BLOCK io;
    for (bool first = true;; first = false) {
        NTSTATUS status = NtQueryDirectoryFile(dir, NULL, NULL, NULL, &io, &entry, sizeof entry, FileDirectoryInformation, NULL, first);
        if (!NT_SUCCESS(status) && status != STATUS_BUFFER_OVERFLOW) break;  // that: only this name did not fit
        Item item = { 0 };
        u32 n = entry.info.FileNameLength;
        if (n > NAME_MOST) continue;  // too long to be started
        for (u32 i = 0; i < n; i++) item.own[i] = entry.info.FileName[i];
        if (entry.info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) item.kind = FOLDER;
        else if (ends_with(item.own, ".xbe")) item.kind = PROGRAM;
        else if (ends_with(item.own, ".iso")) item.kind = ISO;
        else if (ends_with(item.own, ".cci")) item.kind = CCI;
        else continue;
        if ((item.kind == ISO || item.kind == CCI) && other_part(place, item.own, '2', path)) continue;  // shown as its first part
        visit(g, &item);
    }
    NtClose(dir);
    return true;
}

static void walk_list(Gather *g)
{
    const char *s = list->text, *end = s + list->room;
    while (s < end && *s) {
        Item item = { .text = s, .kind = NETWORK };
        if (list->ids) item.id = own_id(hex(s, 8)), item.text = s + 8;
        const char *file = image_file(&item);
        int recent = game_in(network_recent, file, 0);
        item.pinned = game_in(pins, file, item.id) >= 0;
        if (item.pinned || (recent >= 0 && recent < RECENTS)) {
            Item top = item;
            top.top = item.pinned ? PINNED : RECENT + recent;
            visit(g, &top);
        }
        visit(g, &item);
        s += length_of(s) + 1;
    }
}

static bool gather(const Browser *b, Gather *g)
{
    if (b == files) return walk_folder(g);
    walk_list(g);
    return true;
}

// Up to STEP entries before the window's first, put in front of it: how many.
static u32 roll_back(Browser *b, const Item *first)
{
    Gather g = { first, -1, false, b->spare, STEP };
    gather(b, &g);
    u32 keep = b->count + g.kept > WINDOW ? WINDOW - g.kept : b->count;
    if (keep < b->count) b->after = true;
    for (u32 i = keep; i-- > 0;) b->items[i + g.kept] = b->items[i];
    for (u32 i = 0; i < g.kept; i++) b->items[i] = b->spare[g.kept - 1 - i];
    b->count = keep + g.kept;
    b->before = g.total > g.kept;
    return g.kept;
}

// The window around key (NULL: the start), the cursor on it or the next one.
static bool show(Browser *b, const Item *key)
{
    Item copy;
    if (key) copy = *key, key = &copy;
    Gather g = { key, 1, true, b->items, WINDOW };
    b->before = b->after = b->confirm = false;
    b->problem = NULL;
    b->count = b->cursor = 0;
    if (!gather(b, &g)) return false;
    b->count = g.kept, b->after = g.total > g.kept;
    if (key) {
        b->cursor = roll_back(b, key);
        if (b->cursor && b->cursor >= b->count) b->cursor = b->count - 1;
    }
    return true;
}

// --- the drives -----------------------------------------------------------------

// Cerbios' letters: C is partition 2, E 1, F to N 6 to 14.
static const char letters[] = "CEFGHIJKLMN";
static u32 partition(char letter) { return letter == 'C' ? 2 : letter == 'E' ? 1 : 6 + letter - 'F'; }

static void volume_path(char *path, bool second, char letter)
{
    u32 p = partition(letter);
    set(path, PATH, "\\Device\\Harddisk0\\Partition");
    if (second) path[length_of("\\Device\\Harddisk")] = '1';
    char number[3] = { p > 9 ? '1' : '0' + p, p > 9 ? '0' + p - 10 : 0, 0 };
    append(path, PATH, number);
}

static void volume(char *path, const Item *drive)  // "F:", or "HDD1 F:"
{
    bool second = drive->own[1] == 'D';
    volume_path(path, second, drive->own[second ? 5 : 0]);
}

static bool drive_there(char *path)  // its path, which gets a backslash
{
    append(path, PATH, "\\");
    HANDLE dir = dir_open(path);
    if (dir) NtClose(dir);
    return dir != NULL;
}

static bool disc_in(void)
{
    ULONG tray = 0;
    return launch_mounted() || (NT_SUCCESS(HalReadSMBusValue(SMC_ADDRESS, SMC_TRAY, FALSE, &tray)) && (tray & 0x70) == 0x60);
}

static u8 kind_of(const char *name)
{
    return ends_with(name, ".xbe") ? PROGRAM : ends_with(name, ".cci") ? CCI : ISO;
}

/* A drive is mounted at its first use after the title started, which can take most
 * of a minute (partition_state): a thread uses them all once, in the list's order,
 * and again when there are new ones: a USB drive's come and go while a title runs.
 * If the title was paused while it mounted one, that goes on too, but the kernel
 * must not be let to wait for it: it would wait until the title runs again (.27,
 * 2026-12-24: FILES froze). Mounted, it opens without waiting; if it is still not
 * when the title is at rest, it is not formatted, and is left out. */
#define DRIVES (2 * (sizeof letters - 1))
static volatile PKTHREAD mounting;
static volatile u32 passed;  // drives the thread is done with
static volatile bool busy;   // there is a thread
static u32 drives;           // the partitions there were when it set out, a bit each in the list's order

static VOID NTAPI mount_drives(PVOID context)
{
    (void)context;
    mounting = KeGetCurrentThread();
    u32 start = KeTickCount;
    for (; passed < DRIVES; passed++) {
        char path[PATH];
        volume_path(path, passed >= DRIVES / 2, letters[passed % (DRIVES / 2)]);
        while (partition_state(path) == MOUNTING && !title_at_rest()) sleep_ms(10);
        if (partition_state(path) != MOUNTING) drive_there(path);
    }
    if (log_timing) note("drives ready in %u ms", KeTickCount - start);
    mounting = NULL;
    busy = false;
    PsTerminateSystemThread(STATUS_SUCCESS);
}

// Sends the thread out if there are other drives than the last time; opened: or any
// that is not mounted (another stick may have the place of the last one).
static void look_for_drives(bool opened)
{
    u32 there = 0;
    bool all = true;
    for (u32 i = 0; i < DRIVES; i++) {
        char path[PATH];
        volume_path(path, i >= DRIVES / 2, letters[i % (DRIVES / 2)]);
        Mount state = partition_state(path);
        if (state != NO_PARTITION) there |= 1u << i;
        if (state == NOT_MOUNTED || state == MOUNTING) all = false;
    }
    if (busy || (there == drives && !opened)) return;
    drives = there;
    passed = DRIVES;
    if (all) return;
    HANDLE thread;
    passed = 0, busy = true;
    if (NT_SUCCESS(PsCreateSystemThread(&thread, NULL, mount_drives, NULL, FALSE))) NtClose(thread);
    else busy = false, drives = 0;  // no memory: again in a second
}

// The first list: the disc, if there is one, the last games started and the
// drives; the cursor on the drive just left, or else the last game.
static void show_drives(Browser *b, const char *from)
{
    b->count = b->cursor = 0;
    b->before = b->after = b->confirm = false;
    b->problem = NULL;
    b->passed = passed, b->drives = drives;
    if (disc_in()) b->items[b->count++] = (Item){ .kind = DISC };
    bool any = false;
    for (u32 i = 0; i < RECENTS; i++) {
        char *path = b->recent[i];
        if (!nth_game(files_recent, i, path) || partition_state(path) != MOUNTED || !file_exists(path)) continue;
        if (!any && !from) b->cursor = b->count;
        any = true;
        b->items[b->count++] = (Item){ .text = path, .kind = kind_of(path), .top = (u8)(RECENT + i) };
    }
    for (u32 disk = 0; disk < 2; disk++)
        for (u32 i = 0; letters[i]; i++) {
            Item drive = { .kind = DRIVE };
            char name[3] = { letters[i], ':', 0 }, path[PATH];
            set(drive.own, sizeof drive.own, disk ? "HDD1 " : ""), append(drive.own, sizeof drive.own, name);
            volume(path, &drive);
            if (from && length_of(path) == length_of(from)) {
                u32 k = 0;
                while (path[k] && path[k] == from[k]) k++;
                if (!path[k]) b->cursor = b->count;
            }
            Mount state = partition_state(path);
            if (state == NO_PARTITION || (state != MOUNTED && disk * (DRIVES / 2) + i < b->passed)) continue;
            if (state != MOUNTED) drive.kind = BUSY;
            else if (!drive_there(path)) continue;
            b->items[b->count++] = drive;
        }
    if (b->cursor >= b->count) b->cursor = 0;
    place[0] = 0;
}

// Lists the drives again when others are there; the cursor stays on its row.
static void check_drives(Browser *b)
{
    look_for_drives(false);
    if (place[0] && partition_state(place) == NO_PARTITION) show_drives(b, NULL);  // pulled
    if (place[0] || (b->passed == passed && b->drives == drives)) return;
    Item at = b->cursor < b->count ? b->items[b->cursor] : (Item){ 0 };
    bool confirm = b->confirm;
    const char *problem = b->problem;
    show_drives(b, NULL);
    for (u32 i = 0; i < b->count; i++)
        if (order(&b->items[i], &at) == 0) b->cursor = i, b->confirm = confirm, b->problem = problem;
}

// --- the server's list -----------------------------------------------------------

static void drop_list(NetList *l)
{
    if (l && !InterlockedDecrement(&l->users)) ExFreePool(l);
}

static VOID NTAPI ask_server(PVOID context)
{
    NetList *l = context;
    asking = KeGetCurrentThread();
    HANDLE device = file_open(NETISO_DEVICE);
    if (device) {
        IO_STATUS_BLOCK io;
        static const u32 codes[] = { IOCTL_NETISO_TITLES, IOCTL_NETISO_LIST };
        for (u32 i = 0; i < 2; i++) {
            l->ids = codes[i] == IOCTL_NETISO_TITLES;
            if (NT_SUCCESS(NtDeviceIoControlFile(device, NULL, NULL, NULL, &io, codes[i], NULL, 0, l->text, l->room))) break;
        }
        NtClose(device);
    }
    l->ready = true;
    drop_list(l);
    asking = NULL;
    PsTerminateSystemThread(STATUS_SUCCESS);
}

// These must run on while the title is paused: they may hold the network, or a
// drive, when the overlay is closed and opened again.
bool browse_thread(PKTHREAD thread) { return thread == asking || thread == mounting; }

#define ASK_AGAIN_MS 3000
static u32 asked_at;

static void start_asking(Browser *b)
{
    b->empty = "Not enough memory";
    asked_at = KeTickCount;
    u32 room = LIST_BYTES, free = free_kb();
    while (room > LIST_LEAST && free < room / 1024 + LIST_SPARE_KB) room /= 2;
    for (; room >= LIST_LEAST; room /= 2) {
        if (!(list = ExAllocatePool(sizeof *list + room))) continue;
        list->room = room;
        list->ready = false, list->users = 2;
        list->text[0] = list->text[1] = 0;
        HANDLE thread;
        if (NT_SUCCESS(PsCreateSystemThread(&thread, NULL, ask_server, list, FALSE))) {
            NtClose(thread);
            b->empty = "Asking the server...";
            return;
        }
        ExFreePool(list), list = NULL;  // its stack did not fit beside the list
    }
}

static void check_list(Browser *b)
{
    if (!list && KeTickCount - asked_at >= ASK_AGAIN_MS) start_asking(b);  // no memory then
    if (b->count || !list || !list->ready) return;
    if (!list->text[0] && KeTickCount - asked_at >= ASK_AGAIN_MS) {  // none: the server may have missed it, or just started
        drop_list(list), list = NULL;
        start_asking(b);
        if (list) b->empty = "No images found";
        return;
    }
    show(b, NULL);
    b->empty = "No images found";
}

bool browse_network_there(void)
{
    return file_exists(NETISO_DEVICE);
}

// --- the tabs ----------------------------------------------------------------------

static Browser *browser_of(void *context)
{
    Browser **slot = context, *b = *slot;
    if (b || !(b = ExAllocatePool(sizeof *b))) return b;
    *b = (Browser){ 0 };
    *slot = b;
    if (b == network) {
        start_asking(b);
    } else {
        b->empty = "No games here";
        look_for_drives(true);
        if (!place[0] || !show(b, have_last ? &last : NULL)) show_drives(b, NULL);
    }
    return b;
}

// A game's name as shown: without ".iso", and ".1" of a split one.
static void trim(char *name)
{
    u32 n = length_of(name);
    if (n > 4 && name[n - 4] == '.') name[n -= 4] = 0;
    if (n > 2 && name[n - 2] == '.' && name[n - 1] == '1') name[n - 2] = 0;
}

static const char *file_part(const char *path)
{
    const char *name = path;
    for (; *path; path++)
        if (*path == '\\') name = path + 1;
    return name;
}

// Where the list is, short: "F:\Games", or "F:\...\Halo 2".
static void add_place(Browser *b, const char *path)
{
    const char *names = "?EC???FGHIJKLMN", *digits = path + length_of("\\Device\\Harddisk0\\Partition"), *rest = digits;
    while (*rest && *rest != '\\') rest++;
    u32 p = 0;
    while (digits < rest) p = p * 10 + (u32)(*digits++ - '0');
    char drive[3] = { p < length_of(names) ? names[p] : '?', ':', 0 };
    append(b->hint, sizeof b->hint, drive);
    if (length_of(rest) > LONG_NAME) append(b->hint, sizeof b->hint, "\\...\\"), rest = file_part(rest);
    append(b->hint, sizeof b->hint, *rest ? rest : "\\");
}

static void write_hint(Browser *b, const Item *item)
{
    b->hint[0] = 0;
    if (!b->problem && !b->confirm && item->kind == NETWORK) {
        put_short(b->hint, sizeof b->hint, image_file(item));
        append(b->hint, sizeof b->hint, item->pinned ? "\n[A] start   [X] unpin" : "\n[A] start   [X] pin");
        return;
    }
    if (!b->problem && !b->confirm && !item->top && length_of(item->own) > FATX_NAME) {
        put_short(b->hint, sizeof b->hint, item->own);
        append(b->hint, sizeof b->hint, item->kind == FOLDER ? "\n[A] open   [B] up" : "\n[A] start   [B] up");
        return;
    }
    const char *text = b->problem ? b->problem
                       : b->confirm ? "[A] again: leave this game"
                       : item->top ? "[A] start\n"
                       : item->kind == DRIVE ? "[A] open"
                       : item->kind == DISC ? "[A] start the disc"
                       : length_of(item->own) > LONG_NAME ? item->own
                       : item->kind == FOLDER ? "[A] open   [B] up\n" : "[A] start   [B] up\n";
    append(b->hint, sizeof b->hint, text);
    if (text[length_of(text) - 1] == '\n') add_place(b, item->top ? item->text : place);
}

// A recent file as shown: an XBE called "default" under its folder's name.
static void show_file(char *shown, const Item *item)
{
    const char *file = file_part(item->text), *folder = item->text;
    set(shown, SHOWN, file), trim(shown);
    if (item->kind != PROGRAM || length_of(shown) != 7 || !ends_with(item->text, "\\default.xbe")) return;
    for (const char *s = folder; s + 1 < file; s++)
        if (*s == '\\') folder = s + 1;
    set(shown, SHOWN, folder);
    shown[file - folder - 1 < SHOWN ? file - folder - 1 : SHOWN - 1] = 0;
}

static unsigned long fill(void *context, OVERLAY_ROW *rows, unsigned long max)
{
    Browser *b = browser_of(context);
    if (b && b == network) check_list(b);
    if (b && b == files) check_drives(b);
    if (!b || !b->count) {
        rows[0].name = b ? b->empty : "Not enough memory";
        // An empty folder can be left: a row to stand on, for the hint
        if (b == files && b && place[0]) rows[0].hint = "[B] up", rows[0].active = true;
        return 1;
    }
    static const char *const values[] = { ">", ">", "reading...", "in the tray", "XBE", "ISO", "CCI", "" };
    u32 n = b->count < max ? b->count : max;
    for (u32 i = 0; i < n; i++) {
        const Item *item = &b->items[i];
        char *shown = b->shown[i];
        const char *value = values[item->kind];
        if (item->kind == DISC) {
            const char *mounted = launch_mounted();
            set(shown, SHOWN, "Start disc");
            if (mounted) value = file_part(mounted);
        } else if (item->kind == NETWORK) {
            const char *file = image_file(item);
            if (file != item->text) put_utf8(shown, SHOWN, item->text, (u32)(file - item->text) - 1);
            else put_utf8(shown, SHOWN, file, length_of(file)), trim(shown);
            if (item->pinned) value = "[STAR]";
            else if (item->top) value = "[CLOCK]";
        } else if (item->top) {
            show_file(shown, item);
            value = "[CLOCK]";
        } else {
            set(shown, SHOWN, item->own);
            if (item->kind >= PROGRAM) trim(shown);
            if (item->kind == DRIVE) {
                char path[PATH];
                volume(path, item);
                if (partition_on_usb(path)) value = "[USB]";
            }
        }
        rows[i].name = shown;
        set(rows[i].value, sizeof rows[i].value, value);
        rows[i].active = item->kind != BUSY;
        if (i == b->cursor && rows[i].active) write_hint(b, item), rows[i].hint = b->hint;
    }
    return n;
}

// A game is left only on the second A; the dashboard at once.
static bool sure(Browser *b)
{
    if (launch_in_dashboard() || b->confirm) return true;
    b->confirm = true;
    return false;
}

// A game starts: it is the newest of the last ones. Not kept when plugins.ini
// cannot be written, which stops nobody from playing.
static void remember(char *games, const char *key, const char *name)
{
    if (!lists_read) return;
    drop_game(games, name, 0);
    u32 keep = RECENTS;
    do keep_games(games, --keep); while (!add_game(games, name, 0) && keep);
    save_games(key, games);
}

static void press(void *context, unsigned long row)
{
    Browser *b = browser_of(context);
    if (!b || row >= b->count) return;
    b->cursor = row, b->problem = NULL;
    Item item = b->items[row];
    char path[PATH], second[PATH], folder[PATH];

    if (item.kind == DRIVE) {
        volume(place, &item), volume_length = length_of(place);
        if (!show(b, NULL)) show_drives(b, NULL);
        return;
    }
    if (item.kind == FOLDER) {
        u32 before = length_of(place);
        if (before + 1 + length_of(item.own) + 1 + FATX_NAME > LAUNCH_IMAGE_PATH) {
            b->problem = "The path is too long";
            return;
        }
        append(place, PATH, "\\"), append(place, PATH, item.own);
        if (!show(b, NULL)) {
            place[before] = 0;
            show(b, &item);
            b->problem = "Cannot read this folder";
        }
        return;
    }
    if (!sure(b)) return;
    b->confirm = false;
    if (item.kind == DISC) {
        b->problem = launch_disc();
    } else if (item.kind == NETWORK) {
        set(path, PATH, NETISO_DEVICE "\\"), append(path, PATH, image_file(&item));
        b->problem = launch_image(path, NULL, IMAGE_NETWORK);
        if (!b->problem) remember(network_recent, KEY_NETWORK_RECENT, image_file(&item));
    } else {
        set(folder, PATH, item.text ? item.text : place);
        if (item.text) {
            const char *name = file_part(folder);
            set(item.own, sizeof item.own, name);
            folder[name - folder - 1] = 0;
        }
        set(path, PATH, folder), append(path, PATH, item.kind == PROGRAM ? ";" : "\\"), append(path, PATH, item.own);
        if (item.kind == PROGRAM) b->problem = launch_path(path);
        else b->problem = launch_image(path, other_part(folder, item.own, '1', second) ? second : NULL, item.kind == CCI ? IMAGE_CCI : IMAGE_ISO);
        path[length_of(folder)] = '\\';
        if (!b->problem) remember(files_recent, KEY_FILES_RECENT, path);
    }
}

const OVERLAY_TAB browse_files = { .name = "FILES", .icon = OVERLAY_ICON_DISC, .fill = fill, .press = press, .context = &files };
const OVERLAY_TAB browse_network = { .name = "NETWORK", .icon = OVERLAY_ICON_NETWORK, .fill = fill, .press = press, .context = &network };

u32 browse_cursor(const OVERLAY_TAB *tab)
{
    const Browser *b = browser_of(tab->context);
    return b ? b->cursor : 0;
}

// The cursor went to row: the window rolls if entries beyond it come near.
// Returns by how much the rows moved down (up: negative).
int browse_move(const OVERLAY_TAB *tab, u32 row)
{
    Browser *b = browser_of(tab->context);
    if (!b || row >= b->count) return 0;
    if (row != b->cursor) b->confirm = false, b->problem = NULL;
    b->cursor = row;
    if (b->after && row + MARGIN >= b->count && row >= STEP) {
        Gather g = { &b->items[STEP - 1], 1, false, b->spare, WINDOW };
        if (!gather(b, &g) || !g.kept) return 0;
        for (u32 i = 0; i < g.kept; i++) b->items[i] = b->spare[i];
        b->count = g.kept, b->after = g.total > g.kept, b->before = true;
        b->cursor -= STEP;
        if (b->cursor >= b->count) b->cursor = b->count - 1;
        return -STEP;
    }
    if (b->before && row < MARGIN) {
        Item first = b->items[0];
        u32 more = roll_back(b, &first);
        b->cursor += more;
        return (int)more;
    }
    return 0;
}

bool browse_long(const OVERLAY_TAB *tab, u32 page)
{
    const Browser *b = browser_of(tab->context);
    return b && b->count && (b != files || place[0]) && (b->before || b->after || b->count > 2 * page);
}

char browse_letter(const OVERLAY_TAB *tab, int step)
{
    Browser *b = browser_of(tab->context);
    if (!b || b->cursor >= b->count) return 0;
    Item at = b->items[b->cursor];
    // The nearest entry of another letter, or round the end the first or last
    Gather g = { &at, step, false, b->spare, 1, .skip = letter_of(&at) };
    if (!gather(b, &g)) return 0;
    if (!g.kept) {
        g = (Gather){ NULL, step, false, b->spare, 1 };
        if (!gather(b, &g) || !g.kept) return 0;
    }
    at = b->spare[0];
    if (step < 0) {  // that is its letter's last
        g = (Gather){ NULL, 1, false, b->spare, 1, .only = letter_of(&at) };
        if (!gather(b, &g) || !g.kept) return 0;
        at = b->spare[0];
    }
    if (!show(b, &at)) return 0;
    return (char)letter_of(&at);
}

bool browse_pin(const OVERLAY_TAB *tab, u32 row)
{
    Browser *b = browser_of(tab->context);
    if (!b || b != network || row >= b->count) return false;
    Item item = b->items[row];
    const char *file = image_file(&item), *problem = NULL;
    if (!lists_read) {
        problem = "Not enough memory";
    } else if (item.pinned) {
        drop_game(pins, file, item.id);
        if (!save_games(KEY_PINS, pins)) add_game(pins, file, item.id), problem = "Cannot save the pins";
    } else if (!add_game(pins, file, item.id)) {
        problem = "Too many pins";
    } else if (!save_games(KEY_PINS, pins)) {
        drop_game(pins, file, item.id), problem = "Cannot save the pins";
    }
    show(b, &item);
    b->problem = problem;
    return true;
}

// B: takes back an A, or goes up a folder. false: nothing to go back to.
bool browse_back(const OVERLAY_TAB *tab)
{
    Browser *b = browser_of(tab->context);
    if (!b) return false;
    if (b->confirm) {
        b->confirm = false;
        return true;
    }
    if (b != files || !place[0]) return false;
    char from[PATH];
    set(from, PATH, place);
    if (place[volume_length]) {
        Item folder = { .kind = FOLDER };
        const char *name = file_part(from);
        set(folder.own, sizeof folder.own, name);
        place[name - from - 1] = 0;
        if (show(b, &folder)) return true;
        from[volume_length] = 0;
    }
    show_drives(b, from);
    return true;
}

void browse_end(void)
{
    if (files) {
        have_last = files->count != 0;
        if (have_last) last = files->items[files->cursor];
        ExFreePool(files);
    }
    if (network) ExFreePool(network);
    files = network = NULL;
    drop_list(list);
    list = NULL;
}
