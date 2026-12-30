#include "note.h"

static void nowhere(const char *text, ...) { (void)text; }
static void (*log)(const char *text, ...) = nowhere;

// A jump, not a call: the loader knows the plugin by the address note() returns to.
__attribute__((naked)) void note(const char *text, ...) { __asm__("jmp *%0" ::"m"(log)); }

void note_open(const PLUGIN_INFO *info, bool flush)
{
    // The path lies right behind the loader's structure: an older loader's is shorter
    if ((const char *)(info + 1) <= info->path) log = flush ? info->note_now : info->note;
}
