#pragma once
/* ext4d: ext4, ext3 and ext2 for fsd (fsd/api.h), with lwext4's library
 * (ext4.lib), for reading and writing.
 *
 * Changes go through the drive's journal, as in Linux: they are written there
 * first, and to their places later. A power cut or a stick pulled out leaves the
 * drive as it was a moment before, and whoever mounts it next, this plugin
 * or Linux, finishes the rest. That only holds if writes reach the
 * disk in the order they are made (FSD_DISK.in_order). */
#include "../fsd/api.h"
#include "../note.h"
#include "library.h"

typedef unsigned char Byte;
typedef unsigned long long u64;

#define ROOM 64u  // sectors

typedef struct Disk {
    struct ext4_blockdev device;
    struct ext4_blockdev_iface calls;
    FSD_DISK *disk;
    Byte part[FSD_SECTOR], own_part[FSD_SECTOR];  // for ends that are no whole sector: the library's, disk_bytes()'
    Byte *gathered;            // ROOM sectors, NULL: none
    u64 first;                 // where `count` of them go, which begin at `start`
    unsigned start, count;
    bool checked;              // the journal has checksums
    bool failed;               // a write that was already said to be done
} Disk;

void disk_open(Disk *d, FSD_DISK *disk);  // disk.c
bool disk_gather(Disk *d, bool on);       // off: writes what is left; false: d->failed
bool disk_settle(Disk *d);                // writes what was gathered; false: d->failed
bool disk_bytes(Disk *d, u64 at, Byte *to, unsigned count);  // into a reader's buffer
