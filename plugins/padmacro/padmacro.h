#pragma once
/* padmacro: autofire and macros for usbpad's pads, as its add-on
 * (usbpad/api.h version 5). It has no thread: usbpad's timer runs filter.c on
 * each pad's report and usbpad's thread does the file work.
 *
 * Settings are profiles, A to D, of the running title; a port only names the
 * profile it uses (or none: its pad is left alone). Two ports may use the same.
 *
 * filter.c and macro.c know nothing of the console, so they also build on a PC. */
#include <stdbool.h>

typedef unsigned char u8;
typedef unsigned long u32;

/* Buttons as one mask: bits 0-7 the analog ones in the report's order (A, B, X,
 * Y, Black, White, left and right trigger), 8-15 the digital byte. */
#define BIT_WHITE 0x0020u
#define BIT_BLACK 0x0010u
#define BIT_BACK 0x2000u
#define BIT_L3 0x4000u
#define BIT_R3 0x8000u
#define BITS_ANALOG 0x00FFu

/* A macro: events in order, each after its wait. */
#define CONTROLS 20    // the 16 buttons by their bit, then the axes LX LY RX RY
#define AXES 16        // the first axis
#define EVENT_WAIT 255 // a control that is none: only the wait
#define MACRO_EVENTS 4096  // at most, in one
typedef struct Event {
    u8 control;
    signed char value;    // buttons: 1 press, 0 release; axes: percent
    unsigned short wait;  // ms before it
} Event;
/* text up to its line's end into events (at most max kept; NULL: only
 * counted). Returns how many there are, or -1 with *error at the bad word. */
int macro_parse(const char *text, Event *events, u32 max, const char **error);

#define MACROS 12  // one for each analog button and D-pad direction, by bit
/* The events as text macro_parse reads back, at most max bytes with the 0;
 * returns the length, or 0 when it does not fit. */
u32 macro_text(const Event *events, u32 count, char *out, u32 max);

// record.c
enum { RECORD_OFF, RECORD_ARMED, RECORD_WAITING, RECORD_RUNNING, RECORD_ENDING, RECORD_DONE };
typedef struct Recording {
    volatile u8 stage;  // RECORD_*: the menu goes from OFF to ARMED and from DONE to OFF, record_run the rest
    Event *events;
    u32 count, max;     // DONE with count 0: nothing recorded, or given up
    u32 last;           // when the last event was
    u32 down;           // the buttons held
    signed char axis[4];
    u32 axis_ms[4];
} Recording;
/* One ms of the pad being recorded (report NULL: the title does not get it now).
 * Returns 1 when it is ready for the first input, else 0. */
int record_run(Recording *r, u32 modifier, u8 *report, u32 ms);

typedef struct Macro {
    const Event *events;
    u32 count;  // 0: none
} Macro;

typedef struct Profile {
    volatile u32 modifier;  // the button that makes others commands
    volatile u32 speed;     // autofire presses a second, 1 to SPEED_MAX
    Macro macros[MACROS];   // changed only with the filters' DPC kept out
} Profile;
#define SPEED_MAX 30

typedef struct Filter {
    u8 state;
    bool used;     // the modifier was part of a command: it is nothing to the title any more
    bool shown;    // held alone for long: the title sees it
    bool tapping;  // the title gets a tap of it
    u32 since;     // when the modifier went down, or the tap began
    u32 down;      // the buttons held
    u32 target;    // the button of the command (PASS: to be released first)
    volatile u32 fire;  // autofire is on for these
    u32 began[8];  // when each analog button went down
    // the macro being played, or NULL
    const Event *next, *end;
    u32 at;         // when the last event was due
    u32 pressed;    // the buttons it holds
    u8 axes;        // the axes it moved (bits): its own until it ends
    short axis[4];
} Filter;

/* One ms of a pad with this profile: changes its report as the title should see
 * it. Returns 1 when autofire was just turned on for a button, -1 off, else 0. */
int filter_run(Filter *f, const Profile *profile, u8 *report, u32 ms);
void filter_away(Filter *f);  // the title does not get the pad now: what is held is over
u32 filter_targets(u32 modifier);  // the buttons that can have autofire with this modifier

void note(const char *text, ...);  // log.c: a line to E:\Cerbios\padmacro.log
