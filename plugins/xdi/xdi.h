#pragma once
/* xdi.dll's parts' interfaces. */
#include <xboxkrnl/xboxkrnl.h>
#include <stdbool.h>
#include "encode.h"

// xdi.c
void note(const char *text, ...);  // overlay/log.c: a line to E:\Cerbios\xdi.log
u32 now_ms(void);
void sleep_ms(u32 ms);
void send_packet(const void *packet, u32 bytes);  // to the viewer

// capture.c: pictures of the running title, taken at its presents.
typedef struct {
    u32 state;                        // XDI_* (protocol.h)
    u32 source_width, source_height;  // the title's
    u32 width, height;                // the picture's
    bool gpu_scaled;
} CAPTURE;
extern CAPTURE capture;
void capture_start(void);      // PluginEntry: hooks the presents
void capture_chain(void);      // now and then: titles that hook their present themselves
/* The thread's: asks for a picture of the next frame, lines high (less if
 * the title draws fewer). False: one is on its way, or there is no memory. */
bool capture_ask(u32 lines, bool gpu_scale);
bool capture_ready(void);      // the picture asked for is in memory
bool capture_failed(void);     // the GPU has not made it for a long time
// Four lines of the picture, from line 4 * row; *pitch in bytes. Valid until the next call.
const u16 *capture_lines(u32 row, u32 *pitch);
void capture_done(void);       // it may be written over
bool capture_free(void);       // gives the memory back; false while the GPU may still write to it

// sound.c: what the title plays.
void sound_start(void);        // for a new viewer
void sound_poll(void);         // every few ms: sends what was played since
