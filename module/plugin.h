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
} PLUGIN_INFO;
