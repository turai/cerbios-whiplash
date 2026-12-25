#pragma once
/* titlehook: run plugin code after the title's XBE is loaded, before its
 * entry point. Any number of plugins can hook; each calls the one hooked
 * before it, then its own callback.
 *
 * The site is Cerbios' title-start code (CERBIOS_BUILD title_patch_site),
 * 13 bytes:
 *     cmp [config.apply_title_patches], bl; je +5; call builtin_patches
 * The first plugin replaces it with "call <its hook>" and 8 nops, and its
 * hook does what the site did (Cerbios' own APPLYTITLEPATCHES list) before
 * the callback. A later plugin finds that call and redirects it to its own
 * hook (patch_branch, which returns the earlier hook to call first). The
 * overlay is unpacked afresh every boot, so each boot starts from the
 * original site.
 *
 * Plugins load in file name order, so callbacks run in that order too.
 *
 *     #include "../titlehook.h"
 *     static void loaded(void) { ... CerbiosTitleId ... }
 *     if (!titlehook_install(info, loaded)) return STATUS_UNSUCCESSFUL;  // unknown Cerbios build
 *
 * The callback runs at passive level in the thread starting the title,
 * with every register preserved for Cerbios. Header-only: one hook per
 * plugin (static state). */
#include "plugin.h"
#include "cerbios.h"

#define TITLEHOOK_SITE_LENGTH 13

static void (*titlehook_callback)(void);
static void (*titlehook_previous)(void);  // an earlier plugin's hook, or titlehook_original

// What the original site does.
static void titlehook_original(void)
{
    if (CerbiosConfig->apply_title_patches) ((void (*)(void))cerbios_build()->builtin_patches)();
}

static void titlehook_run(void)
{
    titlehook_previous();
    titlehook_callback();
}

// Called from the site: keeps every register for Cerbios (earlier plugins' hooks do the same).
static __attribute__((naked, used)) void titlehook_entry(void)
{
    __asm__ volatile("pushal\n"
                     "call %P0\n"
                     "popal\n"
                     "ret\n" ::"i"(titlehook_run));
}

static int titlehook_site_original(const CERBIOS_BUILD *build)
{
    const unsigned char *site = (const unsigned char *)build->title_patch_site;
    unsigned long flag = build->config + __builtin_offsetof(CERBIOS_CONFIG, apply_title_patches);
    return site[0] == 0x38 && site[1] == 0x1D && *(const unsigned long *)(site + 2) == flag && site[6] == 0x74 &&
           site[7] == 0x05 && site[8] == 0xE8 &&
           build->title_patch_site + TITLEHOOK_SITE_LENGTH + *(const long *)(site + 9) == build->builtin_patches;
}

static int titlehook_site_hooked(const CERBIOS_BUILD *build)
{
    const unsigned char *site = (const unsigned char *)build->title_patch_site;
    if (site[0] != 0xE8) return 0;
    for (int i = 5; i < TITLEHOOK_SITE_LENGTH; i++)
        if (site[i] != 0x90) return 0;
    return 1;
}

// 1 = hooked; 0 = not a Cerbios build this knows (nothing changed).
static int titlehook_install(const PLUGIN_INFO *info, void (*callback)(void))
{
    const CERBIOS_BUILD *build = cerbios_build();
    if (!build) return 0;
    unsigned char *site = (unsigned char *)build->title_patch_site;
    titlehook_callback = callback;

    if (titlehook_site_hooked(build)) {
        titlehook_previous = (void (*)(void))info->patch_branch(site, (void *)titlehook_entry);
        return titlehook_previous != 0;
    }
    if (!titlehook_site_original(build)) return 0;

    titlehook_previous = titlehook_original;
    unsigned char code[TITLEHOOK_SITE_LENGTH];
    unsigned long displacement = (unsigned long)titlehook_entry - ((unsigned long)site + 5);
    code[0] = 0xE8;
    for (int i = 0; i < 4; i++) code[1 + i] = (unsigned char)(displacement >> (8 * i));
    for (int i = 5; i < TITLEHOOK_SITE_LENGTH; i++) code[i] = 0x90;
    info->patch_bytes(site, code, sizeof code);
    return 1;
}
