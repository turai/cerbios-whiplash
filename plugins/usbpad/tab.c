/* The overlay's CONTROLLERS tab: Bluetooth pairing, and for the port chosen
 * its pad and battery, the sticks' dead zones, voicepad's levels and a
 * DualSense's light color, then an add-on's rows (padmacro). Changes
 * act at once and are kept in plugins.ini as that port's own keys (KEY1 to
 * KEY4, over KEY for all ports); its other lines stay as they are. */
#include "usbpad.h"
#include "../ini.h"
#include "../overlay/api.h"

#define ROOT(front) (((front) + 2) & 3)  // as btpad.c

static const OVERLAY *overlay;
static USBPAD_LEVEL level;  // voicepad's (api.h version 4), or NULL

void tab_voice_level(USBPAD_LEVEL function) { level = function; }

enum { DEAD, ANTI_DEAD, SOUND, MIC, LIGHT, KEYS };
static const char *const keys[KEYS] = { "USBPAD_DEADZONE", "USBPAD_ANTIDEADZONE", "VOICEPAD_VOLUME", "VOICEPAD_MICGAIN",
                                         "USBPAD_LIGHT" };
static volatile bool changed[PLAYERS][KEYS];  // by front port
static volatile ULONG changed_ms;

static int value_of(int front, int key)  // percent (LIGHT: light_point); -1: not set
{
    if (key == LIGHT) return light_point(front, 0);
    return key <= ANTI_DEAD ? sticks_zone(ROOT(front), key, 0) : level ? level(ROOT(front), key - SOUND, 0) : -1;
}

static char *put_text(char *out, const char *s)
{
    while ((*out = *s++)) out++;
    return out;
}

static char *put_int(char *out, int value)  // 0 or more
{
    char digits[10];
    int n = 0;
    do digits[n++] = (char)('0' + value % 10); while (value /= 10);
    while (n) *out++ = digits[--n];
    *out = 0;
    return out;
}

// --- the rows -------------------------------------------------------------------

enum { ROW_PAIR = KEYS, ROW_PORT, ROW_TYPE, ROW_ADDON };
static unsigned char kinds[OVERLAY_ROWS];  // what each row shown is: a key, or ROW_*
static unsigned long addon_first;  // the add-on's first row
static int port = -1;  // the front port shown
static bool forgot;  // the pairing row says so until forgot_ms + FORGOT_MS
static ULONG forgot_ms;
static int forgot_port = -1;  // the same, for the port row of a pad forgotten alone
static ULONG forgot_port_ms;
#define FORGOT_MS 3000

static unsigned long fill(void *context, OVERLAY_ROW *rows, unsigned long max)
{
    (void)context;
    unsigned long n = 0;
    if (max < 3 + KEYS) return 0;
    int pairing = btpad_pairing();
    if (pairing >= 0) {
        rows[n].name = "Bluetooth pairing", put_text(rows[n].value, pairing ? "on" : "off");
        if (forgot && KeTickCount - forgot_ms >= FORGOT_MS) forgot = false;
        if (forgot) put_text(rows[n].value, "cleared");
        else if (btpad_connecting()) rows[n].name = "Bluetooth", put_text(rows[n].value, "connecting...");
        if (btpad_stored() && !forgot)
            rows[n].hint = pairing ? "[A] stop looking for a new pad\nHold [BLACK]: forget all paired pads"
                                   : "[A] look for a new pad for 60 seconds\nHold [BLACK]: forget all paired pads";
        else
            rows[n].hint = pairing || forgot ? "[A] stop. Closes by itself after 60 seconds\nor when a pad connects"
                                             : "[A] look for a new pad for 60 seconds";
        rows[n].active = true, kinds[n++] = ROW_PAIR;
    }
    static const char *const ports[PLAYERS] = { "Port 1", "Port 2", "Port 3", "Port 4" };
    for (int front = 0; front < PLAYERS && port < 0; front++)  // first shown: the first pad there is
        if (pads[ROOT(front)].present) port = front;
    int front = port < 0 ? 0 : port;
    const volatile Pad *pad = &pads[ROOT(front)];
    u8 battery = pad->battery;
    rows[n].name = ports[front];
    rows[n].hint = pad->present && btpad_owns(ROOT(front)) ? "Left / right: another port.\nHold [BLACK]: forget this pad"
                                                           : "Left / right: another port.\nThe rows below are its own";
    if (forgot_port >= 0 && KeTickCount - forgot_port_ms >= FORGOT_MS) forgot_port = -1;
    if (forgot_port == front) put_text(rows[n].value, "forgotten");
    else if (!pad->present) put_text(rows[n].value, "empty");
    else if (!battery) put_text(rows[n].value, "connected");
    else {  // the overlay draws the battery
        int percent = (battery & 0x7F) - 1;
        char *at = put_int(put_text(rows[n].value, battery & 0x80 ? "[CHARGING " : "[BATTERY "), percent);
        put_text(put_int(put_text(at, "]"), percent), " %");
    }
    rows[n].active = true, kinds[n++] = ROW_PORT;
    const char *type = !pad->present ? NULL : btpad_owns(ROOT(front)) ? btpad_type(ROOT(front)) : host_pad_type(ROOT(front));
    if (type) rows[n].name = "Controller", put_text(rows[n].value, type), kinds[n++] = ROW_TYPE;
    static const char *const names[LIGHT] = { "Dead zone", "Anti-dead zone", "Sound volume", "Mic volume" };
    static const char *const hints[LIGHT] = {
        "How far a stick moves\nbefore it counts",
        "Skips the game's dead zone, so\nthe smallest move counts",
        "The volume of the headset\non this port",
        "The level of this port's\nmicrophone",
    };
    for (int key = 0; key < LIGHT; key++) {
        if (key >= SOUND && !level) continue;
        int value = value_of(front, key);
        rows[n].name = names[key], rows[n].hint = hints[key], rows[n].active = true;
        if (value < 0) put_text(rows[n].value, "default");
        else put_text(put_int(rows[n].value, value), " %");
        kinds[n++] = (unsigned char)key;
    }
    if (pad->present && (btpad_owns(ROOT(front)) ? btpad_pad_light(ROOT(front)) : host_pad_light(ROOT(front)))) {
        int point = light_point(front, 0), colour = light_colour(front);
        rows[n].name = "Light color", rows[n].hint = "The color of the DualSense's\nlight bar";
        if (!point) put_text(rows[n].value, "player's");
        else {  // the overlay draws the color
            char *at = put_text(rows[n].value, "[COLOR ");
            for (int shift = 20; shift >= 0; shift -= 4) *at++ = "0123456789ABCDEF"[colour >> shift & 15];
            put_text(put_int(put_text(at, "] "), point), " / 16");
        }
        rows[n].active = true, kinds[n++] = LIGHT;
    }
    if (pad_addon()) {
        addon_first = n;
        n += pad_addon()->fill(ROOT(front), rows + n, max - n);
        for (unsigned long i = addon_first; i < n; i++) kinds[i] = ROW_ADDON;
    }
    return n;
}

static void press(void *context, unsigned long row)
{
    (void)context;
    if (kinds[row] == ROW_PAIR) btpad_pair(btpad_pairing() != 1);
    if (kinds[row] == ROW_ADDON) pad_addon()->press(ROOT(port < 0 ? 0 : port), row - addon_first);
}

static void adjust(void *context, unsigned long row, int step)
{
    (void)context;
    int key = kinds[row], front = port < 0 ? 0 : port;
    if (key == ROW_PORT) port = (front + step) & (PLAYERS - 1);
    if (key == ROW_ADDON) pad_addon()->adjust(ROOT(front), row - addon_first, step);
    if (key >= KEYS) return;
    int before = value_of(front, key);
    if (key == LIGHT) light_point(front, step);
    else if (key <= ANTI_DEAD) sticks_zone(ROOT(front), key, step);
    else if (level) level(ROOT(front), key - SOUND, step);
    if (value_of(front, key) == before) return;
    changed_ms = KeTickCount;
    changed[front][key] = true;
}

static void hold(void *context, unsigned long row)
{
    (void)context;
    if (kinds[row] == ROW_ADDON) pad_addon()->hold(ROOT(port < 0 ? 0 : port), row - addon_first);
    if (kinds[row] == ROW_PORT) {
        int front = port < 0 ? 0 : port;
        if (!btpad_owns(ROOT(front))) return;
        btpad_forget_pad(ROOT(front));
        forgot_port = front, forgot_port_ms = KeTickCount;
    }
    if (kinds[row] != ROW_PAIR || !btpad_stored()) return;
    btpad_forget();
    forgot = true, forgot_ms = KeTickCount;
}

static const OVERLAY_TAB tab = { "CONTROLLERS", OVERLAY_ICON_PAD, NULL, fill, press, adjust, NULL, 0, hold };

void tab_title_loaded(void)
{
    if ((overlay = overlay_find())) overlay->add_tab(&tab);
}

// --- keeping the changes ----------------------------------------------------------

/* From host_thread (passive level), every 50 ms: saves once the menu closes,
 * or a second after the last change (the console may be turned off from it). */
void tab_save(void)
{
    bool any = false;
    for (int i = 0; i < PLAYERS * KEYS; i++) any |= changed[i / KEYS][i % KEYS];
    if (!any || (overlay && overlay->paused_ms() && KeTickCount - changed_ms < 1000)) return;
    static char own[PLAYERS * KEYS][32], text[PLAYERS * KEYS][12];  // static: too much for the stack
    INI_SETTING settings[PLAYERS * KEYS];
    ULONG n = 0;
    for (int front = 0; front < PLAYERS; front++)
        for (int key = 0; key < KEYS; key++) {
            if (!changed[front][key]) continue;
            changed[front][key] = false;  // before the value is read: a change now is saved next time
            int value = value_of(front, key);
            put_int(put_text(own[n], keys[key]), front + 1);
            if (value >= 0) put_int(text[n], value);
            else text[n][0] = 0;
            settings[n] = (INI_SETTING){ own[n], text[n] };
            n++;
        }
    note(ini_save(settings, n) ? "settings saved in plugins.ini" : "settings NOT saved in plugins.ini");
}
