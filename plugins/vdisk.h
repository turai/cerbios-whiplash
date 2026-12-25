/* vdisk.h: mounting disc images as the DVD drive, through Cerbios' virtual
 * disc (docs/cerbios-vdisk.md). The mount survives a quick reboot, which then
 * starts the game.
 *
 * Works while a game runs from another image: the old one's slot is only
 * marked (the quick reboot clears it), and the new image takes the other.
 * There are two, and a mount that fails keeps its slot until the reboot: so
 * check that the image opens first, and vdisk_room() if one may be mounted.
 *
 * Passive level. Header-only: each plugin is its own DLL. */
#pragma once
#include <xboxkrnl/xboxkrnl.h>
#include <stdbool.h>
#include "cerbios.h"

#define VDISK_PARTS 2     // Cerbios mounts no more (3.1.0, 0x8002C8E9)
#define VDISK_PATH 0x105  // the longest path of a part

// A slot (1 or 2): in use, and its first part's path.
static inline const volatile unsigned char *vdisk_slot(int slot)
{
    return (const volatile unsigned char *)CERBIOS_VA(vdisk_slots) + slot * CERBIOS_VDISK_SLOT_SIZE;
}

// A mount now would find a slot.
static inline bool vdisk_room(void) { return !vdisk_slot(1)[0] || !vdisk_slot(2)[0]; }

// The path of the image that is the DVD drive now, or NULL.
static inline const char *vdisk_mounted(void)
{
    for (int i = 1; i <= 2; i++)
        if (vdisk_slot(i)[0] && !vdisk_slot(i)[1] && vdisk_slot(i)[0x10]) return (const char *)vdisk_slot(i) + 0x18 + 0x20;
    return NULL;
}

// Mounts an image (NT paths of its parts, in order) in place of what is mounted.
// media: CERBIOS_MEDIA_DVD, or CERBIOS_MEDIA_DVD_CSO for a cci.
static inline NTSTATUS vdisk_mount(const char *const *parts, int count, unsigned char media)
{
    CERBIOS_VDISK_MOUNT mount = { 0 };
    ANSI_STRING name;
    OBJECT_ATTRIBUTES attributes;
    IO_STATUS_BLOCK io;
    HANDLE vdisk;
    mount.parts = (unsigned char)count;
    mount.media = media;
    for (int i = 0; i < count; i++) RtlInitAnsiString(&name, parts[i]), mount.part[i] = (CERBIOS_ANSI_STRING){ name.Length, name.MaximumLength, name.Buffer };
    RtlInitAnsiString(&name, "\\Device\\CdRom0");
    mount.link = (CERBIOS_ANSI_STRING){ name.Length, name.MaximumLength, name.Buffer };

    RtlInitAnsiString(&name, CERBIOS_VDISK_DEVICE);
    InitializeObjectAttributes(&attributes, &name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    NTSTATUS status = NtOpenFile(&vdisk, GENERIC_READ | SYNCHRONIZE, &attributes, &io, FILE_SHARE_READ,
                                 FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE);
    if (!NT_SUCCESS(status)) return status;
    status = NtDeviceIoControlFile(vdisk, NULL, NULL, NULL, &io, CERBIOS_IOCTL_VDISK_MOUNT, &mount, sizeof mount, NULL, 0);
    NtClose(vdisk);
    return status;
}
