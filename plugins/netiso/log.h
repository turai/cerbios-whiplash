#pragma once
#include "../note.h"

/* The running title's stats: built with snapshot_begin/snapshot_line, written
 * by snapshot_save to E:\Cerbios\netiso-title.log (replacing the last one).
 * snapshot_restore, at the next boot, moves them into netiso.log. Both need
 * PASSIVE_LEVEL. */
void snapshot_begin(void);
void snapshot_line(const char *text, ...);
void snapshot_save(void);
void snapshot_restore(void);
