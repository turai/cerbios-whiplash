/* padmacro: see padmacro.h. Files, in E:\Cerbios\padmacro\<TITLEID>\, made by
 * the CONTROLLERS tab when something is changed ("KEY = value" lines, ini.h):
 *   ports.txt            PORT1 = A          the profile of each front port; Off (default): none
 *   A.txt ... D.txt      MODIFIER = Back    or White, Black, L3, R3
 *                        AUTOFIRE_SPEED = 10   presses a second, 1 to 30
 *                        MACRO_Y = +A 50 -A    a button's macro (macro.c); also UP, DOWN, LEFT, RIGHT
 * A profile's file is read when the title starts and when the tab picks it.
 * Which buttons have autofire is not kept: it is off when a title starts. */
#include <xboxkrnl/xboxkrnl.h>
#include "padmacro.h"
#include "../titlehook.h"
#include "../ini.h"
#include "../usbpad/api.h"
#include "../overlay/api.h"

#define PLAYERS USBPAD_PLAYERS
#define PROFILES 4
#define FRONT(player) (((player) + 2) & 3)  // as usbpad's
#define FOLDER "\\Device\\Harddisk0\\Partition1\\Cerbios\\padmacro"
#define SAVE_MS 1000  // after the last change

static const char *const profile_names[PROFILES + 1] = { "Off", "A", "B", "C", "D" };
static const char *const port_keys[PLAYERS] = { "PORT1", "PORT2", "PORT3", "PORT4" };
#define MODIFIERS 5
static const char *const modifier_names[MODIFIERS] = { "Back", "White", "Black", "L3", "R3" };
static const u32 modifier_bits[MODIFIERS] = { BIT_BACK, BIT_WHITE, BIT_BLACK, BIT_L3, BIT_R3 };

static const USBPAD *usb;
static Profile profiles[PROFILES];
static volatile u8 chosen[PLAYERS];  // by player: 0 none, else the profile's number + 1

// The recording being made, one at a time, and what it is for.
static Recording recording;
static volatile int recording_player = -1;  // -1: none, or it is over
static int recorded_player;                 // whose it was
static int recording_profile, recording_button;
#define RECORD_EVENTS 2048

// --- the reports (usbpad's DPC) ---------------------------------------------------

static Filter filters[PLAYERS];
static u8 running[PLAYERS];  // the chosen one the filter's state is of

static void on_report(int player, unsigned char *report, unsigned long ms)
{
    Filter *f = &filters[player];
    u8 profile = chosen[player];
    if (profile != running[player]) {
        running[player] = profile;
        *f = (Filter){ 0 };
        filter_away(f);
    }
    if (recording_player == player) {
        if (record_run(&recording, profiles[recording_profile].modifier, report, ms)) usb->pulse(player, 1);
        filter_away(f);
        if (recording.stage == RECORD_DONE) recording_player = -1;
        return;
    }
    if (!report) filter_away(f);
    if (!report || !profile) return;
    int changed = filter_run(f, &profiles[profile - 1], report, ms);
    if (changed) usb->pulse(player, changed > 0 ? 1 : 2);
}

// --- files ------------------------------------------------------------------------

static volatile bool ports_changed, profile_changed[PROFILES], profile_picked[PROFILES];
static volatile ULONG changed_ms;
static char folder[sizeof FOLDER + 9];  // the title's

static char *put_text(char *out, const char *s)
{
    while ((*out = *s++)) out++;
    return out;
}

static char *put_number(char *out, u32 value)
{
    char digits[10];
    int n = 0;
    do digits[n++] = (char)('0' + value % 10); while (value /= 10);
    while (n) *out++ = digits[--n];
    *out = 0;
    return out;
}

static const char *file_path(const char *name)  // of name.txt in the title's folder; one at a time
{
    static char path[sizeof folder + 16];
    put_text(put_text(put_text(put_text(path, folder), "\\"), name), ".txt");
    return path;
}

static u32 modifier_index(const Profile *p)
{
    u32 i = MODIFIERS - 1;
    while (i && modifier_bits[i] != p->modifier) i--;
    return i;
}

static const char *const macro_keys[MACROS] = {
    "MACRO_A", "MACRO_B", "MACRO_X", "MACRO_Y", "MACRO_BLACK", "MACRO_WHITE", "MACRO_LT", "MACRO_RT",
    "MACRO_UP", "MACRO_DOWN", "MACRO_LEFT", "MACRO_RIGHT",
};

// The macros in a profile's file, in place of those it had.
static void load_macros(int index, const char *text)
{
    static Event *pools[PROFILES];
    Macro macros[MACROS] = { 0 };
    u32 total = 0, count = 0;
    for (int i = 0; i < MACROS; i++) {
        const char *value = ini_value(text, macro_keys[i]), *error;
        int n = value ? macro_parse(value, NULL, 0, &error) : 0;
        if (n < 0) {
            char word[24];
            u32 length = 0;
            while (length < sizeof word - 1 && error[length] > ' ') word[length] = error[length], length++;
            word[length] = 0;
            note("%s.txt: %s is left out, at \"%s\"", profile_names[index + 1], macro_keys[i], word);
            n = 0;
        }
        macros[i].count = (u32)n, total += (u32)n, count += n > 0;
    }
    Event *pool = total ? ExAllocatePool(total * sizeof(Event)) : NULL, *at = pool;
    for (int i = 0; i < MACROS; i++) {
        const char *error;
        if (!pool) macros[i].count = 0;
        if (!macros[i].count) continue;
        macro_parse(ini_value(text, macro_keys[i]), at, macros[i].count, &error);
        macros[i].events = at, at += macros[i].count;
    }
    if (total && !pool) note("%s.txt: no memory for its macros", profile_names[index + 1]);
    else if (total) note("%s.txt: %u macros, %u events", profile_names[index + 1], (ULONG)count, (ULONG)total);
    Event *old = pools[index];
    KIRQL irql = KfRaiseIrql(DISPATCH_LEVEL);  // on_report runs from a DPC
    for (int player = 0; player < PLAYERS; player++)
        if (running[player] == index + 1) filters[player].next = NULL;
    for (int i = 0; i < MACROS; i++) profiles[index].macros[i] = macros[i];
    KfLowerIrql(irql);
    pools[index] = pool;
    if (old) ExFreePool(old);
}

static void load_profile(int index)
{
    Profile *p = &profiles[index];
    char *text = ini_load_file(file_path(profile_names[index + 1]));
    if (!text) return;  // no memory: as it was
    ULONG modifier = 0, speed = 10;
    ini_choice(ini_value(text, "MODIFIER"), modifier_names, MODIFIERS, &modifier);
    ini_number(ini_value(text, "AUTOFIRE_SPEED"), &speed);
    if (!profile_changed[index]) {  // else the tab's values are newer
        p->modifier = modifier_bits[modifier];
        p->speed = speed < 1 ? 1 : speed > SPEED_MAX ? SPEED_MAX : speed;
    }
    load_macros(index, text);
    ini_free(text);
}

static void load(void)
{
    char *text = ini_load_file(file_path("ports"));
    for (int player = 0; player < PLAYERS; player++) {
        ULONG n = 0;
        ini_choice(ini_value(text, port_keys[FRONT(player)]), profile_names, PROFILES + 1, &n);
        chosen[player] = (u8)n;
    }
    ini_free(text);
    for (int i = 0; i < PROFILES; i++) {
        profiles[i].modifier = BIT_BACK, profiles[i].speed = 10;
        load_profile(i);
    }
}

static void make_folder(const char *path)
{
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE handle;
    RtlInitAnsiString(&name, path);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (NT_SUCCESS(NtCreateFile(&handle, FILE_LIST_DIRECTORY | SYNCHRONIZE, &attributes, &io, NULL, FILE_ATTRIBUTE_NORMAL,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, 3 /* FILE_OPEN_IF */,
                                FILE_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT)))
        NtClose(handle);
}

static void save(const char *name, const INI_SETTING *settings, ULONG count)
{
    make_folder(FOLDER);
    make_folder(folder);
    note(ini_save_file(file_path(name), settings, count) ? "%s.txt saved" : "%s.txt NOT saved", name);
}

// button's macro in the profile's file, and the file read again. Empty text: none.
static bool save_macro(int index, int button, const char *text)
{
    const char *name = profile_names[index + 1];
    char *file = ini_load_file(file_path(name));
    bool fits = file && ini_length(file) + ini_length(text) < INI_FILE_MAX - 256;  // a bigger one could not be read back
    ini_free(file);
    make_folder(FOLDER), make_folder(folder);
    INI_SETTING setting = { macro_keys[button], text, true };
    bool ok = fits && ini_save_file(file_path(name), &setting, 1);
    note("%s.txt: %s %s", name, macro_keys[button], !ok ? "NOT saved" : *text ? "saved" : "deleted");
    if (ok) load_profile(index);
    return ok;
}

// A recording that is over: kept if there is something in it.
static void finish_recording(int player)
{
    #define TEXT_MAX 32768
    char *text = recording.count ? ExAllocatePool(TEXT_MAX) : NULL;
    bool ok = text && macro_text(recording.events, recording.count, text, TEXT_MAX);
    if (recording.count) note("recorded %u events", (ULONG)recording.count);
    else note("nothing recorded");
    ok = ok && save_macro(recording_profile, recording_button, text);
    if (text) ExFreePool(text);
    ExFreePool(recording.events);
    recording.events = NULL;
    recording.stage = RECORD_OFF;
    usb->pulse(player, ok ? 2 : 3);
}

static void changed(volatile bool *what)
{
    changed_ms = KeTickCount;
    *what = true;
}

static int delete_profile = -1, delete_button;  // asked by the tab

static void on_idle(void)
{
    if (recording.stage == RECORD_DONE && recording_player < 0) finish_recording(recorded_player);
    if (delete_profile >= 0) save_macro(delete_profile, delete_button, ""), delete_profile = -1;
    for (int i = 0; i < PROFILES; i++)
        if (profile_picked[i]) profile_picked[i] = false, load_profile(i);
    bool any = ports_changed;
    for (int i = 0; i < PROFILES; i++) any |= profile_changed[i];
    if (!any || KeTickCount - changed_ms < SAVE_MS) return;
    if (ports_changed) {
        ports_changed = false;  // before the values are read: a change now is saved next time
        INI_SETTING settings[PLAYERS];
        for (int player = 0; player < PLAYERS; player++)
            settings[FRONT(player)] = (INI_SETTING){ port_keys[FRONT(player)], profile_names[chosen[player]] };
        save("ports", settings, PLAYERS);
    }
    for (int i = 0; i < PROFILES; i++) {
        if (!profile_changed[i]) continue;
        profile_changed[i] = false;
        char speed[12];
        put_number(speed, profiles[i].speed);
        INI_SETTING settings[] = { { "MODIFIER", modifier_names[modifier_index(&profiles[i])] }, { "AUTOFIRE_SPEED", speed } };
        save(profile_names[i + 1], settings, 2);
    }
}

// --- the rows in the CONTROLLERS tab (the overlay's thread) --------------------------

enum { ROW_PROFILE, ROW_MODIFIER, ROW_SPEED, ROW_RECORD, ROW_INFO };  // then what there is, not to select

// The names of the buttons in mask, as many as fit.
static const char *const button_name[MACROS] = { "A", "B", "X", "Y", "Black", "White", "LT", "RT", "Up", "Down", "Left", "Right" };

static void button_names(char *out, u32 mask)
{
    char *at = out;
    for (int i = 0; i < MACROS; i++) {
        if (!(mask >> i & 1)) continue;
        if (at - out > OVERLAY_VALUE - 10) {
            put_text(at, " ...");
            return;
        }
        if (at != out) *at++ = ' ';
        at = put_text(at, button_name[i]);
    }
}

static const u8 speeds[] = { 5, 6, 8, 10, 12, 15, 20, 30 };

static const OVERLAY *overlay;
static int record_button;  // the one shown in ROW_RECORD

// The next button (step -1 or 1; 0: this one, if it will do) that can have a macro.
static int usable_button(int button, int step, u32 modifier)
{
    u32 no = modifier | (modifier == BIT_BACK ? BIT_WHITE : 0);  // Back + White is the overlay's
    button = (button + MACROS + step) % MACROS;
    while (no >> button & 1) button = (button + MACROS + (step < 0 ? -1 : 1)) % MACROS;
    return button;
}

static unsigned long on_fill(int player, OVERLAY_ROW *rows, unsigned long max)
{
    if (max < ROW_INFO + 2) return 0;
    u8 profile = chosen[player];
    rows[ROW_PROFILE].name = "Macro profile", rows[ROW_PROFILE].active = true;
    rows[ROW_PROFILE].hint = "This port's profile. Every\ngame has its own A to D";
    put_text(rows[ROW_PROFILE].value, profile_names[profile]);
    if (!profile) return 1;
    const Profile *p = &profiles[profile - 1];
    rows[ROW_MODIFIER].name = "Modifier", rows[ROW_MODIFIER].active = true;
    rows[ROW_MODIFIER].hint = "Hold it in the game, press a\nbutton: its macro or autofire";
    put_text(rows[ROW_MODIFIER].value, modifier_names[modifier_index(p)]);
    rows[ROW_SPEED].name = "Autofire speed", rows[ROW_SPEED].active = true;
    rows[ROW_SPEED].hint = "Presses a second. A game at\n30 fps sees 15 at most";
    put_text(put_number(rows[ROW_SPEED].value, p->speed), " / s");
    u32 fire = running[player] == profile ? filters[player].fire & filter_targets(p->modifier) : 0;
    record_button = usable_button(record_button, 0, p->modifier);
    bool there = p->macros[record_button].count;
    rows[ROW_RECORD].name = "Record macro", rows[ROW_RECORD].active = overlay != NULL;
    rows[ROW_RECORD].hint = there ? "[A] record it anew\nHold [BLACK]: delete it" : "[A] record: play it, then press\nthe modifier to save it";
    put_text(put_text(rows[ROW_RECORD].value, button_name[record_button]), there ? " (set)" : "");
    unsigned long n = ROW_INFO;
    if (fire) rows[n].name = "Autofire on", button_names(rows[n].value, fire), n++;
    u32 macros = 0;
    for (int i = 0; i < MACROS; i++) macros |= (u32)(p->macros[i].count > 0) << i;
    if (macros) rows[n].name = "Macros", button_names(rows[n].value, macros), n++;
    return n;
}

static void on_press(int player, unsigned long row)
{
    if (row != ROW_RECORD || !chosen[player] || !overlay) return;
    if (recording.stage == RECORD_ARMED) {  // its pad went away before it began
        recording_player = -1;
        recording.stage = RECORD_OFF;
        ExFreePool(recording.events);
    }
    if (recording.stage != RECORD_OFF) return;  // the last one is still being saved
    if (!(recording.events = ExAllocatePool(RECORD_EVENTS * sizeof(Event)))) {
        note("no memory to record");
        return;
    }
    recording.max = RECORD_EVENTS, recording.count = 0, recording.down = ~0u;
    recording_profile = chosen[player] - 1, recording_button = record_button, recorded_player = player;
    recording.stage = RECORD_ARMED;
    recording_player = player;  // last: on_report goes by it
    overlay->close();
}

static void on_hold(int player, unsigned long row)
{
    if (row != ROW_RECORD || !chosen[player] || delete_profile >= 0) return;
    if (!profiles[chosen[player] - 1].macros[record_button].count) return;
    delete_button = record_button, delete_profile = chosen[player] - 1;
}

static void on_adjust(int player, unsigned long row, int step)
{
    if (row == ROW_PROFILE) {
        chosen[player] = (u8)((chosen[player] + PROFILES + 1 + step) % (PROFILES + 1));
        if (chosen[player]) profile_picked[chosen[player] - 1] = true;  // its file may have been changed
        changed(&ports_changed);
        return;
    }
    if (!chosen[player]) return;
    int index = chosen[player] - 1;
    Profile *p = &profiles[index];
    if (row == ROW_RECORD) {
        record_button = usable_button(record_button, step, p->modifier);
        return;
    }
    if (row == ROW_MODIFIER) {
        p->modifier = modifier_bits[(modifier_index(p) + MODIFIERS + (u32)step) % MODIFIERS];
    } else if (row == ROW_SPEED) {
        int n = sizeof speeds, i = step > 0 ? 0 : n - 1;
        while (i >= 0 && i < n && (step > 0 ? speeds[i] <= p->speed : speeds[i] >= p->speed)) i += step > 0 ? 1 : -1;
        if (i < 0 || i >= n) return;
        p->speed = speeds[i];
    } else return;
    changed(&profile_changed[index]);
}

// --- start --------------------------------------------------------------------------

static const USBPAD_ADDON addon = { on_report, on_idle, on_fill, on_press, on_adjust, on_hold };

static void title_loaded(void)  // every plugin is loaded by now
{
    if (!(usb = usbpad_find())) {
        note("no usbpad (version %u or later): nothing to do", (ULONG)USBPAD_VERSION);
        return;
    }
    char *at = put_text(put_text(folder, FOLDER), "\\");
    ULONG title = CerbiosTitleId;
    for (int shift = 28; shift >= 0; shift -= 4) *at++ = "0123456789ABCDEF"[title >> shift & 15];
    *at = 0;
    load();
    overlay = overlay_find();
    if (!usb->addon(&addon)) {
        note("usbpad has another add-on: nothing to do");
        return;
    }
    note("title %08x: ports 1-4 use %s, %s, %s, %s", title, profile_names[chosen[FRONT(0)]], profile_names[chosen[FRONT(1)]],
         profile_names[chosen[FRONT(2)]], profile_names[chosen[FRONT(3)]]);
}

NTSTATUS NTAPI PluginEntry(const PLUGIN_INFO *info)
{
    if (info->abi_version != PLUGIN_ABI_VERSION) return STATUS_UNSUCCESSFUL;
    note_open(info, false);
    if (!titlehook_install(info, title_loaded)) {
        note("unknown Cerbios build: not loaded");
        return STATUS_UNSUCCESSFUL;
    }
    return STATUS_SUCCESS;
}
