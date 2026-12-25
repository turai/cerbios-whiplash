#pragma once
/* The dashboard side of netiso (dash.c) and what it uses from netiso.c. */
#include <xboxkrnl/xboxkrnl.h>
#include "../plugin.h"

/* Starts the network if there is a link, before the title's own can start
 * (their PHY calls must not meet: netiso.c). false: no link, left alone.
 * PASSIVE level. */
bool netiso_start_network(void);

/* The server's image names, each NUL-terminated, then an empty one. With
 * LIST_TITLES, an image whose game the server knows is "<title>;<name>" (title in
 * UTF-8, without ';' and '|'); LIST_IDS puts the title id before each entry, 8
 * hex digits (0: not known). Asks the server (up to ~1 s). Returns the bytes
 * written. PASSIVE level. */
enum { LIST_NAMES, LIST_TITLES, LIST_IDS };
ULONG netiso_names(unsigned char *out, ULONG capacity, int with);

/* Mounts \Device\NetIso0\<name> as the DVD drive through Cerbios' vdisk; the
 * mount survives a quick reboot. PASSIVE level. */
NTSTATUS netiso_mount(const char *name);

/* Adds netiso's script functions to UIX Lite's dashboard when it starts
 * (only the build it knows). Call once from PluginEntry. */
void dash_install(const PLUGIN_INFO *info);
