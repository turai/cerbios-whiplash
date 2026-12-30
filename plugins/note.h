/* note.h: a plugin's log, E:\Cerbios\<the plugin's file name>.log. The code that
 * writes it is in the loader (module/loader.c), once for all plugins; note.c is a
 * plugin's way there and is linked into every plugin that uses it.
 *
 * %s, %S (an ANSI_STRING *), %u, %d, %x and %%; %4u and %08x fill with zeros.
 * Every line starts with the plugin's name, also goes to DbgPrint, and only there
 * above PASSIVE_LEVEL. A log longer than 64 KB is renamed to <name>-old.log at the
 * next start. */
#pragma once
#include "plugin.h"

void note(const char *text, ...);

/* Call it first in PluginEntry: before it, and with a loader from before 2026-12-30,
 * note() does nothing. flush: every line is on the disk before note() returns, for a
 * log that has to tell what came before a hang. It costs some 10 ms a line. */
void note_open(const PLUGIN_INFO *info, bool flush);
