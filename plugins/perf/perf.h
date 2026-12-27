#pragma once
/* perf.dll's parts' interfaces. */
#include <xboxkrnl/xboxkrnl.h>
#include "api.h"

typedef unsigned int u32;
typedef unsigned char u8;

// perf.c
bool perf_window(unsigned long ms, PERF_WINDOW *out);  // api.h
bool menu_open(void);  // the overlay has the title paused
char *put(char *out, const char *s);  // these return the end, where a 0 is
char *put_number(char *out, u32 v);
char *put_tenths(char *out, u32 v_x10);
char *put_rate(char *out, u32 bytes_s);  // "5.8 MB/s", under 1 MB/s "120 KB/s"

void note(const char *text, ...);  // overlay/log.c: a line to E:\Cerbios\perf.log

// The box's settings, from the PERF tab and plugins.ini.
enum { CORNER_RIGHT = 1, CORNER_BOTTOM = 2 };  // neither: top left
extern volatile bool osd_on;
extern volatile u32 osd_corner;
#define OVERSCAN_MAX 10
extern volatile u32 osd_overscan;  // percent of the picture kept free at each edge, 0 to OVERSCAN_MAX
// Writes what the tab changed to plugins.ini, once the menu closes or a second
// after the last change. Passive level, called again and again (osd_thread).
void settings_save(void);

// osd.c: the box over the running title, while osd_on.
void osd_start(void);
