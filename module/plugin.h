#pragma once

#define PLUGIN_ABI_VERSION 1

typedef struct PLUGIN_INFO {
    unsigned long abi_version;
    void *base;
    unsigned long size;
    const char *path;
    void *(__attribute__((stdcall)) *kexport)(unsigned long ordinal);
    void *(__attribute__((stdcall)) *patch_branch)(void *site, void *target);
    void (__attribute__((stdcall)) *patch_bytes)(void *destination, const void *source, unsigned long length);
    // since 2026-12-30; an older loader's structure ends here (plugins/note.c)
    void (*note)(const char *text, ...);      // a line to E:\Cerbios\<the plugin's name>.log and DbgPrint
    void (*note_now)(const char *text, ...);  // the same, and on the disk when it returns
} PLUGIN_INFO;
