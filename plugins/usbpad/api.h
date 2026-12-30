#pragma once
/* What usbpad offers other plugins (the overlay, voicepad, padmacro): \Device\UsbPad,
 * whose extension points at a USBPAD table. Find it with usbpad_find() at
 * passive level; NULL if usbpad is not loaded or older than this header.
 * Versions only grow: what a version adds goes at the end.
 *
 * pads[] is usbpad's own state, written with interrupts off by its timer
 * DPC: copy what you need (a torn read of a report only costs one frame). */
#include <xboxkrnl/xboxkrnl.h>

#define USBPAD_DEVICE "\\Device\\UsbPad"
#define USBPAD_VERSION 6
#define USBPAD_PLAYERS 4

// Byte 2 of a gamepad report (the digital buttons).
#define PAD_UP 0x01
#define PAD_DOWN 0x02
#define PAD_LEFT 0x04
#define PAD_RIGHT 0x08
#define PAD_START 0x10
#define PAD_BACK 0x20
// Bytes 4..11: analog buttons, 0..255.
enum { PAD_A = 4, PAD_B, PAD_X, PAD_Y, PAD_BLACK, PAD_WHITE, PAD_LT, PAD_RT };

typedef struct USBPAD_PAD {
    bool present;
    unsigned char report[20];   // the gamepad report the title sees
    unsigned long report_serial;
    unsigned char rumble[6];
    unsigned long rumble_serial;
    bool guide;
    unsigned char audio;        // version 2: PADAUDIO_*, what the pad itself has for sound
    unsigned char battery;      // version 4: 0 unknown, else its percent + 1, and 0x80 while it charges
    unsigned char bt_slot;      // version 4: a Bluetooth pad's number at Modxo (0-3), which need not be its port's
} USBPAD_PAD;

// USBPAD_PAD.audio
#define PADAUDIO_HEADPHONES 0x01   // headphones or a headset in the pad's jack
#define PADAUDIO_HEADSET_MIC 0x02  // ... with a microphone
#define PADAUDIO_MUTE_BUTTON 0x04  // the pad's mute button is held
#define PADAUDIO_BLUETOOTH 0x40    // a Bluetooth pad (Modxo): its sound goes through Modxo, not usbpad
#define PADAUDIO_USB 0x80          // a USB pad usbpad streams sound to and from (DualSense; Series and 360 pads while a headset is in)

/* A voice provider (voicepad). usbpad calls these from its 1 ms timer DPC
 * with interrupts off, so they only move samples. Samples: 16-bit signed.
 *   rate: the title set player's Communicator to hz (8000-24000; 16000 at plug-in)
 *   speaker: what the title plays on player's Communicator, count mono samples
 *   mic: up to count mono samples for the title; returns how many (the rest is silence)
 *   pad_mic: a USB pad's microphone, count frames of channels samples at hz
 *   pad_speaker: fill a USB pad's output (zeroed first), count frames of
 *     channels samples at hz; false: nothing to play.
 * hz (version 3): 48000 for a DualSense, what a Series pad's headset agreed
 * to, 16000 in and 8000 out for a 360 pad's. */
typedef struct USBPAD_VOICE {
    void (*rate)(int player, unsigned long hz);
    void (*speaker)(int player, const short *samples, unsigned long count);
    unsigned long (*mic)(int player, short *samples, unsigned long count);
    void (*pad_mic)(int player, const short *frames, unsigned long count, unsigned long channels, unsigned long hz);
    bool (*pad_speaker)(int player, short *frames, unsigned long count, unsigned long channels, unsigned long hz);
} USBPAD_VOICE;

// Version 4: voicepad's levels for a player in percent, for the CONTROLLERS tab. which: 0
// output, 1 microphone; steps moves it by that many steps first (0: only read).
typedef int (*USBPAD_LEVEL)(int player, int which, int steps);

/* Version 5: an add-on (padmacro): it changes what the title gets from the pads,
 * and has rows of its own in the CONTROLLERS tab, under the port shown.
 *   report: every ms for each pad there is, from usbpad's timer DPC with
 *     interrupts off (only compute): the 20-byte report, dead zones applied, to change in
 *     place. ms: a clock that pauses and tick count changes do not touch. NULL
 *     instead of the report while the title does not get the pad (the overlay
 *     is open, or no pad): buttons held before that are over.
 *   idle: about every 50 ms from usbpad's thread once the title has started
 *     USB, passive level: files are read and written here.
 *   fill, press, adjust, hold: as OVERLAY_TAB's (overlay/api.h) for player's
 *     rows; row counts from the add-on's first. */
struct OVERLAY_ROW;
typedef struct USBPAD_ADDON {
    void (*report)(int player, unsigned char *report, unsigned long ms);
    void (*idle)(void);
    unsigned long (*fill)(int player, struct OVERLAY_ROW *rows, unsigned long max);
    void (*press)(int player, unsigned long row);
    void (*adjust)(int player, unsigned long row, int step);
    void (*hold)(int player, unsigned long row);
} USBPAD_ADDON;

/* Version 6: a class driver (usbdrive): USB devices that are no controllers and
 * have a bulk endpoint each way are offered to it.
 *   attach: a device was found; true: the driver takes it.
 *   detach: it is gone. Transfers that were running have ended.
 * Both from usbpad's thread, passive level: hand the work to a thread of your own. */
typedef struct USBPAD_USB {
    int id;  // for the calls below; a device plugged in again gets another
    unsigned short vendor, product;
    unsigned char klass, subclass, protocol, interface;
    unsigned char bulk_in, bulk_out;  // the endpoints' addresses
    unsigned char front;  // the front port, 1-4; 5: the port on USB1, inside the console
} USBPAD_USB;

typedef struct USBPAD_CLASS {
    bool (*attach)(const USBPAD_USB *device);
    void (*detach)(int id);
} USBPAD_CLASS;

/* One piece of a bulk transfer. data must be in memory from
 * MmAllocateContiguousMemory. moved: how much of it went. */
typedef struct USBPAD_BULK {
    void *data;
    unsigned long length, moved;
    bool in;  // from the device
} USBPAD_BULK;

enum {
    USBPAD_USB_OK = 0,
    USBPAD_USB_STALL = -1,    // the device refused: clear the endpoint's halt before the next one
    USBPAD_USB_SHORT = -2,    // less came than asked for, before the last piece from the device
    USBPAD_USB_ERROR = -3,
    USBPAD_USB_TIMEOUT = -4,
    USBPAD_USB_GONE = -5,
};

typedef struct USBPAD {
    unsigned long version;  // USBPAD_VERSION
    const volatile USBPAD_PAD *pads;  // [USBPAD_PLAYERS], by player
    /* Hold the given digital buttons (PAD_START...) in every present pad's
     * report the title sees, on top of what is pressed; 0 releases. */
    void (*hold)(unsigned char digital);
    /* While set, the title sees all pads idle (the overlay owns them). */
    void (*mute)(bool on);
    // version 2
    /* The voice provider, or NULL. Passive level. Set it before the first
     * communicator(); take it away only once every Communicator is off. */
    void (*voice)(const USBPAD_VOICE *provider);
    /* Plugs (on) or pulls a Communicator in player's controller (its top
     * slot) for the title. While one is in, a USB pad with sound
     * (PADAUDIO_USB) streams its microphone and output. Passive level. */
    void (*communicator)(int player, bool on);
    // A USB pad's mute light (the DualSense's mute button). Passive level.
    void (*mute_light)(int player, bool on);
    // version 4
    /* Offers voicepad's levels (NULL: takes them back). usbpad shows them and
     * keeps them in plugins.ini. Passive level. */
    void (*voice_level)(USBPAD_LEVEL function);
    // version 5
    /* Adds the add-on, for as long as the title runs (kept by pointer; every
     * function must be there); false if there is one already. */
    bool (*addon)(const USBPAD_ADDON *addon);
    /* Shakes player's pad count times, shortly, over whatever rumble the title
     * asks for, which comes back after. Any level. */
    void (*pulse)(int player, int count);
    // version 6; all at passive level, from any thread
    /* Sets the class driver, for as long as the title runs (kept by pointer);
     * false if there is one already. */
    bool (*usb_class)(const USBPAD_CLASS *driver);
    /* Starts the bus without waiting for the title to start USB (something is
     * to be read from a drive before that). true: whatever was plugged in at
     * the start has been offered by now. */
    bool (*usb_start)(void);
    /* A control request; index is the interface or endpoint. Returns the
     * bytes moved, or one of USBPAD_USB_*. */
    int (*usb_control)(int id, unsigned char type, unsigned char request, unsigned short value, unsigned short index,
                       unsigned short length, void *data);
    /* Runs all pieces in one go: those to the device in their order, those from
     * it in theirs, both directions at the same time (a command and its data
     * need no round trip each). At most 64 KB. USBPAD_USB_*. */
    int (*usb_bulk)(int id, USBPAD_BULK *pieces, int count, unsigned long timeout_ms);
} USBPAD;

static inline const USBPAD *usbpad_find(void)
{
    ANSI_STRING name;
    PDEVICE_OBJECT device;
    RtlInitAnsiString(&name, USBPAD_DEVICE);
    if (!NT_SUCCESS(ObReferenceObjectByName(&name, 0, IoDeviceObjectType, NULL, (PVOID *)&device))) return NULL;
    const USBPAD *table = device->DeviceExtension ? *(const USBPAD **)device->DeviceExtension : NULL;
    ObfDereferenceObject(device);
    return table && table->version >= USBPAD_VERSION ? table : NULL;
}
