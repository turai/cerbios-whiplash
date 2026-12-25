#pragma once
/* What the overlay offers title plugins: \Device\Overlay, whose extension
 * points at an OVERLAY table. Find it with overlay_find() at passive level
 * (a titlehook callback is the right place: every plugin is loaded by then);
 * NULL if the overlay is not loaded or is another version.
 *
 * A plugin adds switches for the running title. The overlay shows them on
 * two tabs that only exist once something is on them:
 *   MODS     switches that act now (OVERLAY_LIVE) or at the title's next
 *            load of that data (OVERLAY_NEXT_LOAD, e.g. the next race)
 *   PATCHES  switches that need the title restarted (OVERLAY_RESTART); the
 *            plugin keeps the choice itself (its ini) for the next start
 *
 * A plugin can also add a tab of its own (add_tab): rows it fills, A and
 * D-pad left/right on them, and the animated icon shown beside the panel
 * while the tab is open: one of the built-in icons (the dash's own meshes,
 * OVERLAY_ICON_*), or OVERLAY_ICON_CUSTOM with an icon the plugin added
 * (add_icon), drawn by its own code with gpu.dll every frame of the GPU view.
 *
 * Everything added lives until the next title start (plugins are reloaded
 * then). The overlay calls back in its own thread at passive level, with the
 * title paused. Items and icons passed to add_* are copied; a tab is kept by
 * pointer (it must stay, and the plugin may change its icon at any time).
 * Strings and contexts must stay. */

#define OVERLAY_DEVICE "\\Device\\Overlay"
#define OVERLAY_VERSION 6
#define OVERLAY_MAX_ITEMS 16
#define OVERLAY_MAX_TABS 8
#define OVERLAY_MAX_ICONS 8
#define OVERLAY_ROWS 32    // a tab has at most this many rows (7 fit; the list scrolls)
#define OVERLAY_VALUE 32   // bytes of a row's value, with the 0

enum { OVERLAY_LIVE, OVERLAY_NEXT_LOAD, OVERLAY_RESTART };

// The icon beside the panel. Built-in ones turn slowly; one whose mesh the
// console's dash does not have shows the orb instead.
enum {
    OVERLAY_ICON_ORB,       // the dash's main menu orb (0: the default)
    OVERLAY_ICON_CONSOLE,   // the console, from the dash's settings
    OVERLAY_ICON_DISC,      // a disc, from the dash's music player
    OVERLAY_ICON_INSIGNIA,  // the Xbox insignia, from the dash's settings
    OVERLAY_ICON_NETWORK,   // the network cable, from the dash's settings
    OVERLAY_ICON_PAD,       // a controller: our own model, from E:\Cerbios\overlay\pad.ovi
    OVERLAY_ICON_POWER,     // auto shutdown's, from the dash's settings
    OVERLAY_ICON_CUSTOM = 255  // the plugin's own: OVERLAY_TAB.custom names it (add_icon)
};

typedef struct OVERLAY_ITEM {
    const char *name;                 // row label, short ("Tire smoke")
    unsigned long when;               // OVERLAY_LIVE / _NEXT_LOAD / _RESTART
    bool (*get)(void *context);       // on or off now
    void (*set)(void *context, bool on);
    void *context;
} OVERLAY_ITEM;

// A row of a plugin's tab, as fill() writes it.
typedef struct OVERLAY_ROW {
    const char *name;           // the label, left
    char value[OVERLAY_VALUE];  // shown right ("on", "1200 rpm"); may be empty. "[BATTERY 80]" first draws a
                                // battery (percent) before the text, "[CHARGING 80]" one with a bolt,
                                // "[COLOR FF8000]" a swatch of that colour (RRGGBB)
    const char *hint;           // the panel's text while the row is selected; may be NULL. Up to two
                                // lines ("\n" or wrapped); [A] [B] [X] [Y] [BLACK] [WHITE] draw the button
    bool active;                // A or left/right does something here: it can be selected (else shown
                                // as plain information, and the cursor passes it by)
} OVERLAY_ROW;

typedef struct OVERLAY_TAB {
    const char *name;  // the tab's title, upper case like the others ("FAN")
    unsigned long icon;  // OVERLAY_ICON_*; may change any time
    const char *custom;  // with OVERLAY_ICON_CUSTOM: add_icon's name (unknown: the orb)
    // The rows now, at most max: called when the tab is shown, after A or
    // left/right, and about once a second (only changed rows are redrawn).
    unsigned long (*fill)(void *context, OVERLAY_ROW *rows, unsigned long max);
    void (*press)(void *context, unsigned long row);              // A; may be NULL
    void (*adjust)(void *context, unsigned long row, int step);  // D-pad left -1, right +1; may be NULL
    void *context;
    unsigned long icon_speed;  // built-in icons and the orb: percent of their own pace (0: 100); may change any time
    // v5: Black held for 2 seconds on a row, once per hold: for what must not happen by
    // accident (say so in the row's hint); may be NULL
    void (*hold)(void *context, unsigned long row);
} OVERLAY_TAB;

// Where an icon goes: the orb's square on screen, in pixels.
typedef struct OVERLAY_BOX { float x, y, size; } OVERLAY_BOX;

// An animated icon, drawn with gpu.dll (gpu/api.h) inside the overlay's
// frame: any call but BeginFrame/EndFrame. Blending is on (SRC_ALPHA,
// ONE_MINUS_SRC_ALPHA) and texturing off when draw is called; leave them so.
// gpu is a const GPU *; seconds counts from the overlay's opening.
typedef struct OVERLAY_ICON {
    const char *name;
    void (*draw)(void *context, const void *gpu, const OVERLAY_BOX *box, float seconds);
    void *context;
} OVERLAY_ICON;

typedef struct OVERLAY {
    unsigned long version;  // OVERLAY_VERSION
    // Adds a switch (copied); false when full.
    bool (*add)(const OVERLAY_ITEM *item);
    // Adds a tab, after the overlay's own first ones (kept: it must stay); false when full.
    bool (*add_tab)(const OVERLAY_TAB *tab);
    // Adds an icon tabs can name (copied); false when full or the name is taken.
    bool (*add_icon)(const OVERLAY_ICON *icon);
    // v4: KeQueryInterruptTime in ms when the title was paused (open now), or 0
    // when it runs: figures of the title's own, not the overlay's (perf.dll).
    unsigned long (*paused_ms)(void);
    // v6: closes the menu, as B does: for a tab whose press() goes on in the title.
    void (*close)(void);
} OVERLAY;

static inline const OVERLAY *overlay_find(void)
{
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, OVERLAY_DEVICE);
    if (!NT_SUCCESS(ObReferenceObjectByName(&name, 0, IoDeviceObjectType, NULL, (PVOID *)&device))) return NULL;
    const OVERLAY *table = device->DeviceExtension ? *(const OVERLAY **)device->DeviceExtension : NULL;
    ObfDereferenceObject(device);
    return table && table->version == OVERLAY_VERSION ? table : NULL;
}
