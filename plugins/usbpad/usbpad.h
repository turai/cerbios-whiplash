#pragma once
/* usbpad: pads the title's own USB stack does not know (360, HID) appear to
 * it as original Xbox gamepads.
 *
 * Every title links its own USB stack (the XDK's OHCD, USBD and XID), which
 * drives USB0 (0xFED00000, IRQ 1, the four controller ports) directly. usbpad
 * traps that register page (mmiotrap.h) and gives the title a model of the
 * controller (vohci.c) with one gamepad per player port, while its own driver
 * (host.c) runs the real controller and reads whatever is plugged in
 * (pads.c translates each kind into the gamepad's report).
 *
 * Locking: one CPU. The model and the pads' state are touched with
 * interrupts off (register traps arrive through the page-fault interrupt
 * gate); host.c's lists at DISPATCH_LEVEL. */
#include <xboxkrnl/xboxkrnl.h>
#include "../mmiotrap.h"
#include "../note.h"

#define USB0 0xFED00000u
#define USB0_ALIAS 0xFED01000u
#define USB0_IRQ 1
#define USB1 0xFED08000u  // the chip's second controller, not trapped: titles leave it alone
#define PLAYERS 4

// The gamepad the title sees on a player port. Written by host.c/pads.c,
// read by vohci.c, interrupts off.
typedef struct Pad {
    bool present;
    u8 report[20];       // the gamepad's input report (XID: 00 14 buttons ... sticks)
    u32 report_serial;   // bumped on every change
    u8 rumble[6];        // what the motors are to do, as the title's output report (00 06 left right)
    u32 rumble_serial;
    bool guide;          // the pad's Guide/PS button, which the original has no place for (for an overlay)
    u8 audio;            // PADAUDIO_* (api.h): the pad's own sound
    u8 battery;          // 0 unknown, else percent + 1 (0x80: charging)
    u8 bt_slot;          // a Bluetooth pad's number at Modxo
} Pad;
extern Pad pads[PLAYERS];

// usbpad.c
/* The report the title sees for a player (the pad's, with the overlay's
 * hold/mute and an add-on's changes) into report (if not NULL); returns its serial, which
 * changes whenever that report does. Interrupts off. */
u32 title_report(int player, u8 *report);
void title_rumble(int player, const u8 *data);  // the title's output report (6 bytes) for the pad. Interrupts off
void pad_attach(int player);
void pad_detach(int player);
/* The voice provider (api.h: voicepad) or NULL, and each player's mute light
 * as voicepad wants it (pads.c shows it on a USB DualSense). */
#include "api.h"
extern const USBPAD_VOICE *volatile voice;
extern volatile bool mute_lights[PLAYERS];
const USBPAD_ADDON *pad_addon(void);  // the add-on (api.h: padmacro), or NULL

// vohci.c
int __cdecl vohci_fault(MmioFrame *f);
void vohci_run(void);              // the 1 ms frames that are due, from the timer DPC
void vohci_ports_changed(void);    // a pad came or went, or the title is not muted any more
extern volatile bool muted;        // usbpad.c: the overlay has paused the title
void vohci_fast_poll(void);         // USBPAD_POLL1MS: endpoints at 1 ms (call before titles enumerate)
/* Communicators (voicepad): plugs or pulls one in player's controller's top
 * slot (passive); and whether one is in. */
void vohci_communicator(int player, bool on);
bool vohci_communicator_in(int player);
extern PKINTERRUPT volatile vohci_title_interrupt;
extern u32 vohci_stats[8];

// host.c
extern bool log_counts;            // USBPAD_LOG: counts in the log every 10 s
int host_start(void);              // takes the real controller; 0 on success
void host_poll(void);              // every ms, DISPATCH_LEVEL
void host_stop(void);              // before a reboot
bool host_settled(void);           // the pads plugged in when the title started have their ports
const char *host_pad_type(int player);  // the wired pad on a port, for people; NULL: none
bool host_pad_light(int player);   // that pad is a DualSense
bool host_plugged(int player);     // something is plugged into this port
VOID NTAPI host_thread(PVOID context);  // finds devices; never returns
// for a class driver (api.h version 6)
bool host_usb_class(const USBPAD_CLASS *driver);
bool host_usb_start(void);
int host_usb_control(int id, u8 type, u8 request, u16 value, u16 index, u16 length, void *data);
int host_usb_bulk(int id, USBPAD_BULK *pieces, int count, ULONG timeout_ms);

// btpad.c: Bluetooth pads from a Pico W Modxo
bool btpad_start(void);            // passive; false: no Modxo with btpad

// pads.c: USBPAD_DEADZONE / USBPAD_ANTIDEADZONE (and ...1-4 for one front port), applied to
// every pad's sticks (report bytes 12-19) before the report is set; and USBPAD_LIGHT.
void pads_settings(void);          // reads them all; at start, passive
void sticks_shape(int player, u8 *report);
int sticks_zone(int player, int which, int steps);  // 0 dead, 1 anti-dead zone: moved by steps percent; now (-1: not set)
/* A DualSense's light bar, by front port (0-3): one of LIGHTS points on the
 * rainbow, 1 red and on through the hues, or 0: the player's own colour. */
#define LIGHTS 16
int light_point(int front, int steps);  // moved by steps (it wraps); now
int light_colour(int front);       // that point's 0xRRGGBB; -1: the player's own
void btpad_poll(void);             // every ms, DISPATCH_LEVEL
void btpad_note(void);             // Modxo's log into ours; passive
bool btpad_owns(int player);       // a Bluetooth pad has this port
void btpad_yield(int player);      // a wired pad came to it: the Bluetooth pad moves to a free port, if any; passive
const char *btpad_type(int player);  // the Bluetooth pad on a port, for people; passive
bool btpad_pad_light(int player);  // that pad is a DualSense, and Modxo can set its light; passive
int btpad_pairing(void);           // 1 looking for new pads, 0 not, -1 no Bluetooth
bool btpad_connecting(void);       // a pad is being connected, not usable yet
int btpad_stored(void);            // paired pads the Pico keeps (15: not known yet)
void btpad_forget(void);           // drops them all and opens pairing
void btpad_forget_pad(int player);  // only the Bluetooth pad on this root port
void btpad_pair(bool on);          // opens (60 s, or until a pad connects) or closes that

// tab.c: the overlay's CONTROLLERS tab
void tab_title_loaded(void);       // titlehook's callback
void tab_voice_level(USBPAD_LEVEL function);
void tab_save(void);               // changed settings into plugins.ini, when due; passive
